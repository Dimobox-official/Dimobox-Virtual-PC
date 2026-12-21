#include "PcTest.h"
#include "PcState.h"
#include "VmConfig.h"
#include "PcMachine.h"
#include "PcHyper.h"
#include "PcDemo.h"
#include "X86Emitter.h"
#include "PcFrontend.h"
#include "DiskImage.h"
#include "PcShell.h"
#include "PcGui.h"
#include "PcHttp.h"
#include "PcVolume.h"
#include "PcShared.h"
#include "PcUsbDisk.h"
#include "PcBootLogo.h"
#include "PcProfile.h"
#include "Lang.h"

#include <cmath>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <iostream>
#include <map>
#include <share.h>
#include <memory>
#include <string>
#include <thread>
#include <vector>


namespace
{

    int passed = 0;
    int failed = 0;

    void Check(bool ok, const std::string& name)
    {
        std::cout << (ok ? "[PASS] " : "[FAIL] ") << name << "\n";

        if (ok)
        {
            passed++;
        }
        else
        {
            failed++;
        }
    }

    const uint32_t Mark = 0x4F0;


    // состояние процессора для разбора проваленного теста
    void Dump(PcMachine& m)
    {
        PcCpu& c = m.cpu;

        char line[256];

        std::snprintf(line, sizeof(line),
            "       eip=%08X cs=%04X cpl=%d cr0=%08X eflags=%08X esp=%08X exc=%d halted=%d mark=%d\n",
            c.eip, c.seg[PcCpu::CS].sel, c.cpl, c.cr0, c.eflags, c.r[PcCpu::ESP],
            c.lastException, c.halted ? 1 : 0, m.ram[0x4F0]);

        std::cout << line;
    }


    std::unique_ptr<PcMachine> NewMachine(const std::string& floppy = "", const std::string& hdd = "")
    {
        PcConfig cfg;

        cfg.ramMb = 16;
        cfg.floppy = floppy;
        cfg.hdd = hdd;
        cfg.postDelayMs = 0;

        auto m = std::make_unique<PcMachine>(cfg);

        m->PowerOn();

        return m;
    }


    // код с 0000:7C00 в реальном режиме, прерывания выключены
    void LoadReal(PcMachine& m, const X86Emitter& e)
    {
        std::memcpy(m.ram + e.origin, e.code.data(), e.code.size());

        PcCpu& c = m.cpu;

        // реальный режим с нуля: предыдущий тест мог оставить защищённый режим и страницы
        c.Reset();

        for (int s = 0; s < 6; s++)
        {
            c.LoadSegReal(s, 0);
        }

        for (uint32_t& x : c.r)
        {
            x = 0;
        }

        c.r[PcCpu::ESP] = 0x7000;
        c.eip = e.origin;
        c.eflags = 2;
        c.halted = false;

        m.ram[Mark] = 0;

        // режим гипервизора: новое состояние процессора — и в виртуальный процессор
        if (m.hv)
        {
            m.hv->LoadState();
        }
    }


    // до HLT (без прерываний) или до установки метки
    void RunSteps(PcMachine& m, int maxSteps = 200000)
    {
        for (int i = 0; i < maxSteps && !m.cpu.halted && m.ram[Mark] == 0; i++)
        {
            m.cpu.Step();
        }
    }


    // с устройствами и реальным временем, пока не появится метка
    bool RunUntilMark(PcMachine& m, int maxMs)
    {
        auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(maxMs);

        while (m.ram[Mark] == 0 && std::chrono::steady_clock::now() < until)
        {
            if (!m.RunSlice(5000))
            {
                std::this_thread::sleep_for(std::chrono::microseconds(200));
            }
        }

        // режим гипервизора: регистры — из виртуального процессора (тесты их проверяют)
        if (m.hv)
        {
            m.hv->SaveState();
        }

        // отладка режима гипервизора: почему не дошли до метки
        if (m.ram[Mark] == 0 && !PcHyper::forceOff)
        {
            std::printf("    hv: %s exits=%llu failure=%s cs:ip %04X:%08X halted=%d\n", m.hyperStatus.c_str(),
                m.hv ? (unsigned long long)m.hv->exits : 0ull, m.hv ? m.hv->failure.c_str() : "-", m.cpu.seg[PcCpu::CS].sel, m.cpu.eip, m.cpu.halted ? 1 : 0);
        }

        return m.ram[Mark] != 0;
    }


    // mov byte [4F0h], 1; cli; hlt
    void EmitMark16(X86Emitter& e)
    {
        e.Bytes({ 0xC6, 0x06, 0xF0, 0x04, 0x01, 0xFA, 0xF4 });
    }

    // то же в 32-битном коде
    void EmitMark32(X86Emitter& e)
    {
        e.Bytes({ 0xC6, 0x05, 0xF0, 0x04, 0x00, 0x00, 0x01, 0xFA, 0xF4 });
    }


    std::string TempFile(const std::string& name)
    {
        return (std::filesystem::temp_directory_path() / name).string();
    }


    bool WriteFile(const std::string& path, const std::vector<uint8_t>& data)
    {
        FILE* f = nullptr;

        if (fopen_s(&f, path.c_str(), "wb") != 0 || !f)
        {
            return false;
        }

        bool ok = fwrite(data.data(), 1, data.size(), f) == data.size();

        fclose(f);

        return ok;
    }


    // GDT: 08 код0, 10 данные0, 18 код3, 20 данные3, 28 TSS, 30 TSS2
    void EmitGdt(X86Emitter& e)
    {
        e.Align(8);
        e.Label("gdt");
        e.Bytes({ 0, 0, 0, 0, 0, 0, 0, 0 });
        e.Bytes({ 0xFF, 0xFF, 0, 0, 0, 0x9A, 0xCF, 0 });
        e.Bytes({ 0xFF, 0xFF, 0, 0, 0, 0x92, 0xCF, 0 });
        e.Bytes({ 0xFF, 0xFF, 0, 0, 0, 0xFA, 0xCF, 0 });
        e.Bytes({ 0xFF, 0xFF, 0, 0, 0, 0xF2, 0xCF, 0 });
        e.Bytes({ 0x67, 0x00 }); e.Abs16("tss"); e.Bytes({ 0x00, 0x89, 0x00, 0x00 });
        e.Bytes({ 0x67, 0x00 }); e.Abs16("tss2"); e.Bytes({ 0x00, 0x89, 0x00, 0x00 });
        e.Label("gdtr");
        e.Word(7 * 8 - 1);
        e.Abs32("gdt");
    }


    // переход в 32-битный защищённый режим, сегменты данных = 10h, ESP = 7000h
    void EmitEnterPm(X86Emitter& e)
    {
        e.Byte(0xFA);
        e.Bytes({ 0x0F, 0x01, 0x16 }); e.Abs16("gdtr");
        e.Bytes({ 0x0F, 0x20, 0xC0, 0x0C, 0x01, 0x0F, 0x22, 0xC0 });
        e.Byte(0xEA); e.Abs16("pm"); e.Word(0x08);
        e.Label("pm");
        e.Bytes({ 0x66, 0xB8, 0x10, 0x00, 0x8E, 0xD8, 0x8E, 0xC0, 0x8E, 0xD0, 0x8E, 0xE0, 0x8E, 0xE8 });
        e.Byte(0xBC); e.Dword(0x7000);
    }


    // шлюз прерывания IDT: обработчик ниже 64 КБ
    void EmitGate(X86Emitter& e, const char* handler, int dpl)
    {
        e.Abs16(handler);
        e.Word(0x08);
        e.Word((uint16_t)(0x8E00 | (dpl << 13)));
        e.Word(0);
    }


    // ---------------- реальный режим ----------------

    void TestRealBasics()
    {
        auto m = NewMachine();

        {
            X86Emitter e(0x7C00);
            e.Bytes({ 0xB8, 0x34, 0x12, 0x05, 0x11, 0x11, 0xF4 });
            LoadReal(*m, e);
            RunSteps(*m);
            Check(m->cpu.Reg16(PcCpu::EAX) == 0x2345, "real: mov/add ax");
        }

        {
            X86Emitter e(0x7C00);
            e.Bytes({ 0xB0, 0xFF, 0x04, 0x01, 0xF4 });
            LoadReal(*m, e);
            RunSteps(*m);
            Check(m->cpu.Reg8(0) == 0 && m->cpu.Flag(PcCpu::FlagCF) && m->cpu.Flag(PcCpu::FlagZF), "real: add al carry and zero");
        }

        {
            X86Emitter e(0x7C00);
            e.Bytes({ 0xB0, 0x80, 0x2C, 0x01, 0xF4 });
            LoadReal(*m, e);
            RunSteps(*m);
            Check(m->cpu.Reg8(0) == 0x7F && m->cpu.Flag(PcCpu::FlagOF), "real: sub overflow");
        }

        {
            X86Emitter e(0x7C00);
            e.Bytes({ 0x66, 0xB8, 0x78, 0x56, 0x34, 0x12, 0x66, 0xC1, 0xE0, 0x04, 0xF4 });
            LoadReal(*m, e);
            RunSteps(*m);
            Check(m->cpu.r[PcCpu::EAX] == 0x23456780, "real: 32-bit operand prefix");
        }

        {
            X86Emitter e(0x7C00);
            e.Bytes({ 0xBB, 0x00, 0x05, 0xBE, 0x10, 0x00, 0xC6, 0x40, 0x05, 0x77, 0xF4 });
            LoadReal(*m, e);
            RunSteps(*m);
            Check(m->ram[0x515] == 0x77, "real: [bx+si+disp8] addressing");
        }

        {
            X86Emitter e(0x7C00);
            e.Bytes({ 0xB8, 0x01, 0x00 });
            e.Byte(0xE8); e.Rel16("f");
            e.Byte(0xF4);
            e.Label("f");
            e.Bytes({ 0x05, 0x02, 0x00, 0xC3 });
            e.Finish();
            LoadReal(*m, e);
            RunSteps(*m);
            Check(m->cpu.Reg16(PcCpu::EAX) == 3 && m->cpu.r[PcCpu::ESP] == 0x7000, "real: call/ret");
        }

        {
            X86Emitter e(0x7C00);
            e.Bytes({ 0xB8, 0xE8, 0x03, 0xBB, 0x07, 0x00, 0xF7, 0xE3, 0xB9, 0x03, 0x00, 0xF7, 0xF1, 0xF4 });
            LoadReal(*m, e);
            RunSteps(*m);
            Check(m->cpu.Reg16(PcCpu::EAX) == 2333 && m->cpu.Reg16(PcCpu::EDX) == 1, "real: mul/div");
        }

        {
            std::memcpy(m->ram + 0x600, "ABCDEF", 6);
            X86Emitter e(0x7C00);
            e.Bytes({ 0xBE, 0x00, 0x06, 0xBF, 0x00, 0x07, 0xB9, 0x06, 0x00, 0xFC, 0xF3, 0xA4, 0xF4 });
            LoadReal(*m, e);
            RunSteps(*m);
            Check(std::memcmp(m->ram + 0x700, "ABCDEF", 6) == 0 && m->cpu.Reg16(PcCpu::ECX) == 0, "real: rep movsb");
        }

        {
            std::memcpy(m->ram + 0x600, "ABCDEF", 6);
            X86Emitter e(0x7C00);
            e.Bytes({ 0xBF, 0x00, 0x06, 0xB0, 0x44, 0xB9, 0x06, 0x00, 0xFC, 0xF2, 0xAE, 0xF4 });
            LoadReal(*m, e);
            RunSteps(*m);
            Check(m->cpu.Reg16(PcCpu::EDI) == 0x604 && m->cpu.Reg16(PcCpu::ECX) == 2, "real: repne scasb");
        }

        {
            X86Emitter e(0x7C00);
            e.Bytes({ 0xB0, 0x81, 0xD0, 0xC0, 0xF4 });
            LoadReal(*m, e);
            RunSteps(*m);
            Check(m->cpu.Reg8(0) == 0x03 && m->cpu.Flag(PcCpu::FlagCF), "real: rol al,1");
        }

        {
            X86Emitter e(0x7C00);
            e.Bytes({ 0xB0, 0x19, 0x04, 0x28, 0x27, 0xF4 });
            LoadReal(*m, e);
            RunSteps(*m);
            Check(m->cpu.Reg8(0) == 0x47, "real: daa");
        }

        {
            // деление на ноль -> вектор 0 (обработчик на 7E00)
            X86Emitter e(0x7C00);
            e.Bytes({ 0xC7, 0x06, 0x00, 0x00, 0x00, 0x7E });     // mov word [0], 7E00h
            e.Bytes({ 0xC7, 0x06, 0x02, 0x00, 0x00, 0x00 });     // mov word [2], 0
            e.Bytes({ 0xB3, 0x00, 0xF6, 0xF3, 0xF4 });           // mov bl,0; div bl
            e.Fill(0x7E00);
            e.Bytes({ 0xB8, 0xEF, 0xBE, 0xF4 });                 // mov ax,0BEEFh; hlt
            LoadReal(*m, e);
            RunSteps(*m);
            Check(m->cpu.Reg16(PcCpu::EAX) == 0xBEEF && m->cpu.lastException == 0, "real: divide error -> INT 0");
        }

        {
            // UD2 -> вектор 6
            X86Emitter e(0x7C00);
            e.Bytes({ 0xC7, 0x06, 0x18, 0x00, 0x00, 0x7E });
            e.Bytes({ 0xC7, 0x06, 0x1A, 0x00, 0x00, 0x00 });
            e.Bytes({ 0x0F, 0x0B, 0xF4 });
            e.Fill(0x7E00);
            e.Bytes({ 0xB8, 0x06, 0x06, 0xF4 });
            LoadReal(*m, e);
            RunSteps(*m);
            Check(m->cpu.Reg16(PcCpu::EAX) == 0x0606, "real: UD2 -> INT 6");
        }

        {
            X86Emitter e(0x7C00);
            e.Bytes({ 0x66, 0x31, 0xC0, 0x0F, 0xA2, 0xF4 });
            LoadReal(*m, e);
            RunSteps(*m);
            Check(m->cpu.r[PcCpu::EBX] == 0x756E6547 && m->cpu.r[PcCpu::EAX] >= 1, "real: cpuid leaf 0");
        }

        {
            // bsf, bswap, xadd, cmpxchg в 32 битах
            X86Emitter e(0x7C00);
            e.Bytes({ 0x66, 0xB8, 0x00, 0x01, 0x00, 0x00 });     // mov eax,100h
            e.Bytes({ 0x66, 0x0F, 0xBC, 0xD8 });                 // bsf ebx,eax  -> 8
            e.Bytes({ 0x66, 0xB9, 0x11, 0x22, 0x33, 0x44 });     // mov ecx,44332211h
            e.Bytes({ 0x66, 0x0F, 0xC9 });                       // bswap ecx
            e.Bytes({ 0x66, 0xBA, 0x05, 0x00, 0x00, 0x00 });     // mov edx,5
            e.Bytes({ 0x66, 0xBE, 0x03, 0x00, 0x00, 0x00 });     // mov esi,3
            e.Bytes({ 0x66, 0x0F, 0xC1, 0xF2 });                 // xadd edx,esi -> edx=8, esi=5
            e.Byte(0xF4);
            LoadReal(*m, e);
            RunSteps(*m);
            Check(m->cpu.r[PcCpu::EBX] == 8 && m->cpu.r[PcCpu::ECX] == 0x11223344 &&
                m->cpu.r[PcCpu::EDX] == 8 && m->cpu.r[PcCpu::ESI] == 5, "real: bsf/bswap/xadd");
        }

        {
            // A20 выключен: FFFF:0010 попадает в 0
            X86Emitter e(0x7C00);
            e.Bytes({ 0xB0, 0x00, 0xE6, 0x92 });                 // out 92h, 0
            e.Bytes({ 0xB8, 0xFF, 0xFF, 0x8E, 0xC0 });           // es = FFFFh
            e.Bytes({ 0x26, 0xC6, 0x06, 0x10, 0x00, 0x5A });     // mov byte es:[10h], 5Ah
            e.Bytes({ 0xB0, 0x02, 0xE6, 0x92 });                 // A20 on
            e.Bytes({ 0x26, 0xC6, 0x06, 0x10, 0x00, 0xA5 });     // mov byte es:[10h], A5h
            e.Byte(0xF4);
            LoadReal(*m, e);
            RunSteps(*m);
            Check(m->ram[0] == 0x5A && m->ram[0x100000] == 0xA5, "real: A20 gate via port 92h");
        }
    }


    // ---------------- BIOS ----------------

    void TestBios()
    {
        auto m = NewMachine();

        {
            X86Emitter e(0x7C00);
            e.Bytes({ 0xB8, 0x03, 0x00, 0xCD, 0x10 });
            e.Bytes({ 0xB4, 0x0E, 0xB0, 0x5A, 0xCD, 0x10 });
            EmitMark16(e);
            LoadReal(*m, e);
            RunUntilMark(*m, 1000);
            Check(m->ram[0xB8000] == 'Z' && m->ram[0x450] == 1, "bios: INT 10h teletype");
        }

        {
            const uint8_t keys[2] = { 0x1E, 0x9E };
            m->PressKeys(keys, 2);

            X86Emitter e(0x7C00);
            e.Bytes({ 0xB4, 0x00, 0xCD, 0x16 });
            EmitMark16(e);
            LoadReal(*m, e);
            bool done = RunUntilMark(*m, 2000);
            Check(done && m->cpu.Reg16(PcCpu::EAX) == 0x1E61, "bios: keyboard IRQ1 -> INT 16h");
        }

        {
            X86Emitter e(0x7C00);
            e.Bytes({ 0xB4, 0x88, 0xCD, 0x15 });
            EmitMark16(e);
            LoadReal(*m, e);
            RunUntilMark(*m, 1000);
            Check(m->cpu.Reg16(PcCpu::EAX) == 15 * 1024, "bios: INT 15h AH=88h");
        }

        {
            X86Emitter e(0x7C00);
            e.Bytes({ 0x66, 0x31, 0xDB });                       // xor ebx,ebx
            e.Bytes({ 0x66, 0xBA, 0x50, 0x41, 0x4D, 0x53 });     // mov edx,'SMAP'
            e.Bytes({ 0x66, 0xB8, 0x20, 0xE8, 0x00, 0x00 });     // mov eax,0E820h
            e.Bytes({ 0x66, 0xB9, 0x14, 0x00, 0x00, 0x00 });     // mov ecx,20
            e.Bytes({ 0xBF, 0x00, 0x05 });                       // mov di,500h
            e.Bytes({ 0xCD, 0x15 });
            EmitMark16(e);
            LoadReal(*m, e);
            RunUntilMark(*m, 1000);
            uint32_t len;
            std::memcpy(&len, m->ram + 0x508, 4);
            Check(m->cpu.r[PcCpu::EAX] == 0x534D4150 && m->cpu.r[PcCpu::EBX] == 1 && len == 0x9FC00, "bios: INT 15h E820");
        }

        {
            X86Emitter e(0x7C00);
            e.Bytes({ 0xB4, 0x02, 0xCD, 0x1A });
            EmitMark16(e);
            LoadReal(*m, e);
            RunUntilMark(*m, 1000);
            Check(!m->cpu.Flag(PcCpu::FlagCF) && m->cpu.Reg8(5) < 0x24, "bios: INT 1Ah RTC time");
        }

        {
            // таймер: тики BDA растут через IRQ0
            X86Emitter e(0x7C00);
            e.Bytes({ 0xFB });                                   // sti
            e.Bytes({ 0x66, 0xA1, 0x6C, 0x04 });                 // mov eax,[46Ch]
            e.Label("w");
            e.Byte(0xF4);
            e.Bytes({ 0x66, 0x3B, 0x06, 0x6C, 0x04 });           // cmp eax,[46Ch]
            e.Byte(0x74); e.Rel8("w");
            EmitMark16(e);
            e.Finish();
            LoadReal(*m, e);
            Check(RunUntilMark(*m, 2000), "bios: timer IRQ0 advances ticks");
        }

        {
            // контроллер клавиатуры: самотест AAh -> 55h
            X86Emitter e(0x7C00);
            e.Bytes({ 0xB0, 0xAA, 0xE6, 0x64 });
            e.Label("w");
            e.Bytes({ 0xE4, 0x64, 0xA8, 0x01 });
            e.Byte(0x74); e.Rel8("w");
            e.Bytes({ 0xE4, 0x60, 0xF4 });
            e.Finish();
            LoadReal(*m, e);
            RunSteps(*m);
            Check(m->cpu.Reg8(0) == 0x55, "8042: self test");
        }
    }


    void TestDisks()
    {
        std::string floppyPath = TempFile("dimobox_test_floppy.img");
        std::string hddPath = TempFile("dimobox_test_hdd.img");

        std::vector<uint8_t> floppy(1474560, 0);

        for (int i = 0; i < 512; i++)
        {
            floppy[512 + i] = (uint8_t)(i * 7);
        }

        floppy[0] = 0xF4;

        std::vector<uint8_t> hdd(4 * 1024 * 1024, 0);

        for (int i = 0; i < 512; i++)
        {
            hdd[5 * 512 + i] = (uint8_t)(i ^ 0x5A);
        }

        bool written = WriteFile(floppyPath, floppy) && WriteFile(hddPath, hdd);

        Check(written, "disk: temporary images created");

        auto m = NewMachine(floppyPath, hddPath);

        {
            X86Emitter e(0x7C00);
            e.Bytes({ 0xB8, 0x01, 0x02, 0xB9, 0x02, 0x00, 0xBA, 0x00, 0x00, 0xBB, 0x00, 0x08, 0xCD, 0x13 });
            EmitMark16(e);
            LoadReal(*m, e);
            RunUntilMark(*m, 1000);
            Check(!m->cpu.Flag(PcCpu::FlagCF) && std::memcmp(m->ram + 0x800, floppy.data() + 512, 512) == 0, "disk: INT 13h read floppy");
        }

        {
            X86Emitter e(0x7C00);
            e.Bytes({ 0xB4, 0x08, 0xB2, 0x00, 0xCD, 0x13 });
            EmitMark16(e);
            LoadReal(*m, e);
            RunUntilMark(*m, 1000);
            Check(m->cpu.Reg8(3) == 4 && m->cpu.Reg8(5) == 79 && m->cpu.Reg8(1) == 18 && m->cpu.Reg8(6) == 1, "disk: INT 13h AH=08h floppy");
        }

        {
            // INT 13h AH=42h: LBA 5 жёсткого диска в 0000:0A00
            X86Emitter e(0x7C00);
            e.Bytes({ 0xB4, 0x42, 0xB2, 0x80 });
            e.Byte(0xBE); e.Abs16("dap");
            e.Bytes({ 0xCD, 0x13 });
            EmitMark16(e);
            e.Label("dap");
            e.Bytes({ 0x10, 0x00, 0x01, 0x00, 0x00, 0x0A, 0x00, 0x00, 5, 0, 0, 0, 0, 0, 0, 0 });
            e.Finish();
            LoadReal(*m, e);
            RunUntilMark(*m, 1000);
            Check(!m->cpu.Flag(PcCpu::FlagCF) && std::memcmp(m->ram + 0xA00, hdd.data() + 5 * 512, 512) == 0, "disk: INT 13h AH=42h LBA read");
        }

        {
            // ATA PIO: READ SECTORS LBA 5 -> 0000:0900
            X86Emitter e(0x7C00);
            e.Bytes({ 0xBA, 0xF6, 0x01, 0xB0, 0xE0, 0xEE });     // 1F6 = E0
            e.Bytes({ 0xBA, 0xF2, 0x01, 0xB0, 0x01, 0xEE });     // count = 1
            e.Bytes({ 0xBA, 0xF3, 0x01, 0xB0, 0x05, 0xEE });     // lba 0..7 = 5
            e.Bytes({ 0xBA, 0xF4, 0x01, 0xB0, 0x00, 0xEE });
            e.Bytes({ 0xBA, 0xF5, 0x01, 0xEE });
            e.Bytes({ 0xBA, 0xF7, 0x01, 0xB0, 0x20, 0xEE });     // READ SECTORS
            e.Label("w");
            e.Bytes({ 0xEC, 0xA8, 0x08 });
            e.Byte(0x74); e.Rel8("w");
            e.Bytes({ 0xBA, 0xF0, 0x01, 0xBF, 0x00, 0x09, 0xB9, 0x00, 0x01, 0xFC, 0xF3, 0x6D });   // rep insw
            e.Byte(0xF4);
            e.Finish();
            LoadReal(*m, e);
            RunSteps(*m);
            Check(std::memcmp(m->ram + 0x900, hdd.data() + 5 * 512, 512) == 0, "ata: PIO read sector");
            Check(m->bootHleStats.pioBytes == 0, "ata: HLE off by default");
            m->config.bootHle = true;
            m->PowerOn();
            LoadReal(*m, e);
            std::memset(m->ram + 0x900, 0x77, 512);
            const auto before = m->ioCount[0x1F0];
            RunSteps(*m);
            Check(m->bootHleStats.pioBytes == 508 && m->ioCount[0x1F0] - before == 256 &&
                m->cpu.Reg16(PcCpu::EDI) == 0xB00 && !m->cpu.Reg16(PcCpu::ECX) &&
                !(m->IoRead(0x1F7, 1) & 8) &&
                !std::memcmp(m->ram + 0x900, hdd.data() + 5 * 512, 512), "ata: HLE INSW data, port count, DRQ, DI and CX");
            // Same sector read with 32-bit operands and a page boundary inside the transfer.
            e.code.resize(e.code.size() - 13);
            e.Bytes({ 0xBA, 0xF0, 0x01, 0xBF, 0x80, 0x1F, 0xB9, 0x80, 0x00, 0xFC, 0x66, 0xF3, 0x6D, 0xF4 });
            LoadReal(*m, e);
            const auto prev = m->bootHleStats.pioBytes;
            RunSteps(*m);
            Check(m->bootHleStats.pioBytes - prev == 500 && m->cpu.Reg16(PcCpu::EDI) == 0x2180 &&
                !m->cpu.Reg16(PcCpu::ECX) && !(m->IoRead(0x1F7, 1) & 8) &&
                !std::memcmp(m->ram + 0x1F80, hdd.data() + 5 * 512, 512), "ata: HLE INSD crossing a page");
            m->config.bootHle = false;
            m->PowerOn();
        }

        {
            // ATA IDENTIFY: слова 60..61 = число секторов
            X86Emitter e(0x7C00);
            e.Bytes({ 0xBA, 0xF6, 0x01, 0xB0, 0xA0, 0xEE });
            e.Bytes({ 0xBA, 0xF7, 0x01, 0xB0, 0xEC, 0xEE });
            e.Label("w");
            e.Bytes({ 0xEC, 0xA8, 0x08 });
            e.Byte(0x74); e.Rel8("w");
            e.Bytes({ 0xBA, 0xF0, 0x01, 0xBF, 0x00, 0x0C, 0xB9, 0x00, 0x01, 0xFC, 0xF3, 0x6D });
            e.Byte(0xF4);
            e.Finish();
            LoadReal(*m, e);
            RunSteps(*m);
            uint32_t sectors;
            std::memcpy(&sectors, m->ram + 0xC00 + 120, 4);
            Check(sectors == 8192, "ata: IDENTIFY sector count");
        }

        m.reset();

        std::filesystem::remove(floppyPath);
        std::filesystem::remove(hddPath);
    }


    // ---------------- защищённый режим ----------------

    void TestProtected()
    {
        auto m = NewMachine();

        {
            X86Emitter e(0x7C00);
            EmitEnterPm(e);
            e.Byte(0xB8); e.Dword(0xCAFEBABE);                   // mov eax, CAFEBABEh
            e.Byte(0xA3); e.Dword(0x4F4);                        // mov [4F4h], eax
            EmitMark32(e);
            EmitGdt(e);
            e.Label("tss"); e.Label("tss2");
            e.Finish();
            LoadReal(*m, e);
            RunSteps(*m);
            uint32_t v;
            std::memcpy(&v, m->ram + 0x4F4, 4);
            Check(v == 0xCAFEBABE && m->cpu.ProtectedMode() && m->cpu.seg[PcCpu::CS].big, "pm: switch to 32-bit protected mode");
        }

        {
            // быстрый путь StringOp: REP MOVSD через границы страниц (приёмник не выровнен), REP MOVSB с наложением
            // (процессор размножает байт), REP STOSW до стыка страниц
            auto ms = NewMachine();
            X86Emitter e(0x7C00);
            EmitEnterPm(e);
            e.Byte(0xFC);                                        // cld
            e.Byte(0xBE); e.Dword(0x30004);                      // mov esi, 30004h
            e.Byte(0xBF); e.Dword(0x41002);                      // mov edi, 41002h
            e.Byte(0xB9); e.Dword(0xBF0);                        // mov ecx, BF0h (двойных слов)
            e.Bytes({ 0xF3, 0xA5 });                             // rep movsd
            e.Bytes({ 0x89, 0x35 }); e.Dword(0x4E0);             // mov [4E0h], esi
            e.Bytes({ 0x89, 0x3D }); e.Dword(0x4E4);             // mov [4E4h], edi
            e.Byte(0xBE); e.Dword(0x50000);
            e.Byte(0xBF); e.Dword(0x50001);
            e.Byte(0xB9); e.Dword(31);
            e.Bytes({ 0xF3, 0xA4 });                             // rep movsb с наложением
            e.Byte(0xBE); e.Dword(0x51FC0);
            e.Byte(0xBF); e.Dword(0x51FCC);
            e.Byte(0xB9); e.Dword(1500);
            e.Bytes({ 0xF3, 0xA5 });
            e.Byte(0xBE); e.Dword(0x54100);
            e.Byte(0xBF); e.Dword(0x54103);
            e.Byte(0xB9); e.Dword(119);
            e.Bytes({ 0xF3, 0xA5 });
            e.Byte(0xBF); e.Dword(0x60FFE);
            e.Byte(0xB8); e.Dword(0xBEEF);
            e.Byte(0xB9); e.Dword(5);
            e.Bytes({ 0x66, 0xF3, 0xAB });                       // rep stosw
            EmitMark32(e);
            EmitGdt(e);
            e.Label("tss"); e.Label("tss2");
            e.Finish();
            LoadReal(*ms, e);

            for (uint32_t i = 0; i < 0x3000; i++)
            {
                ms->ram[0x30000 + i] = (uint8_t)(i * 7 + 1);
            }

            ms->ram[0x50000] = 0x5A;
            for (int i = 0; i < 12; ++i) ms->ram[0x51FC0 + i] = uint8_t(i + 1);
            uint8_t expected[480]{};
            for (int i = 0; i < 480; ++i) ms->ram[0x54100 + i] = expected[i] = uint8_t(i * 5 + 2);
            for (int i = 0; i < 119; ++i) std::memmove(expected + i * 4 + 3, expected + i * 4, 4);
            RunSteps(*ms);

            uint32_t esi, edi;
            std::memcpy(&esi, ms->ram + 0x4E0, 4);
            std::memcpy(&edi, ms->ram + 0x4E4, 4);

            bool same = true;

            for (uint32_t i = 0; i < 32; i++)
            {
                same = same && ms->ram[0x50000 + i] == 0x5A;
            }

            Check(std::memcmp(ms->ram + 0x41002, ms->ram + 0x30004, 0x2FC0) == 0 && esi == 0x32FC4 && edi == 0x43FC2 &&
                ms->ram[0x43FC2] == 0, "pm: rep movsd across pages");
            Check(same && ms->ram[0x50020] == 0, "pm: rep movsb overlap replicates byte");
            bool pattern = true;
            for (int i = 0; i < 6012; ++i) pattern &= ms->ram[0x51FC0 + i] == i % 12 + 1;
            Check(pattern && !ms->ram[0x51FC0 + 6012], "pm: rep movsd repeating 12 bytes across pages");
            Check(!std::memcmp(expected, ms->ram + 0x54100, sizeof(expected)), "pm: rep movsd partial overlap");
            Check(ms->ram[0x60FFE] == 0xEF && ms->ram[0x60FFF] == 0xBE && ms->ram[0x61007] == 0xBE && ms->ram[0x61008] == 0 &&
                ms->cpu.r[PcCpu::ECX] == 0, "pm: rep stosw");
        }

        {
            // Линейный кадр: разные границы страниц у источника и приёмника.
            auto ms = NewMachine();
            const uint32_t fb = ms->lfb;
            X86Emitter e(0x7C00);
            EmitEnterPm(e);
            e.Byte(0xFC);
            e.Byte(0xBE); e.Dword(0x30004);
            e.Byte(0xBF); e.Dword(fb + 0xFF8);
            e.Byte(0xB9); e.Dword(0x810);
            e.Bytes({ 0xF3, 0xA5 });                             // rep movsd
            e.Bytes({ 0x89, 0x3D }); e.Dword(0x4E4);             // сохранить EDI
            e.Byte(0xBF); e.Dword(fb + 0x4FFE);
            e.Byte(0xB8); e.Dword(0xBEEF);
            e.Byte(0xB9); e.Dword(17);
            e.Bytes({ 0x66, 0xF3, 0xAB });                       // rep stosw
            e.Byte(0xBF); e.Dword(fb + 0x6001);
            e.Byte(0xB9); e.Dword(8195);
            const uint32_t repIp = e.Here();
            e.Bytes({ 0xF3, 0xAA });                             // rep stosb
            EmitMark32(e);
            EmitGdt(e);
            e.Label("tss"); e.Label("tss2");
            e.Finish();
            LoadReal(*ms, e);
            auto* v = ms->vram.data();
            std::memset(v, 0xCD, 0x9000);
            for (uint32_t i = 0; i < 0x2040; i++) ms->ram[0x30004 + i] = (uint8_t)(i * 13 + 3);

            for (int i = 0; i < 100 && ms->cpu.eip != repIp; i++) ms->cpu.Step();
            ms->cpu.Step();
            Check(ms->cpu.eip == repIp && ms->cpu.r[PcCpu::ECX] == 3 && ms->cpu.r[PcCpu::EDI] == fb + 0x8001 &&
                v[0x8000] == 0xEF && v[0x8001] == 0xCD, "pm: interruptible rep stosb to VRAM");
            RunSteps(*ms);
            uint32_t edi;
            std::memcpy(&edi, ms->ram + 0x4E4, sizeof(edi));
            Check(std::memcmp(v + 0xFF8, ms->ram + 0x30004, 0x2040) == 0 && v[0xFF7] == 0xCD && v[0x3038] == 0xCD &&
                ms->cpu.r[PcCpu::ESI] == 0x32044 && edi == fb + 0x3038, "pm: rep movsd RAM to VRAM across pages");
            bool filled = v[0x4FFD] == 0xCD && v[0x5020] == 0xCD && v[0x6000] == 0xCD && v[0x8004] == 0xCD;
            for (int i = 0; i < 34; i++) filled &= v[0x4FFE + i] == ((i & 1) ? 0xBE : 0xEF);
            for (int i = 0; i < 8195; i++) filled &= v[0x6001 + i] == 0xEF;
            Check(filled && ms->cpu.r[PcCpu::ECX] == 0 && ms->cpu.r[PcCpu::EDI] == fb + 0x8004,
                "pm: rep stosw and resumed stosb to VRAM");

            // GR0B включает сдвиг адреса. Обычная заливка подряд здесь недопустима.
            ms->cirrus.enabled = true;
            ms->cirrus.Reset();
            ms->cirrus.gr[0x0B] = 2;
            X86Emitter shifted(0x7C00);
            EmitEnterPm(shifted);
            shifted.Byte(0xBF); shifted.Dword(fb + 0x100);
            shifted.Byte(0xB8); shifted.Dword(0x5A);
            shifted.Byte(0xB9); shifted.Dword(8);
            shifted.Bytes({ 0xFC, 0xF3, 0xAA });
            EmitMark32(shifted);
            EmitGdt(shifted);
            shifted.Label("tss"); shifted.Label("tss2");
            shifted.Finish();
            LoadReal(*ms, shifted);
            std::memset(v, 0xCD, 0x1000);
            RunSteps(*ms);
            bool correct = v[0x100] == 0xCD;
            for (int i = 0; i < 64; i++) correct &= v[0x800 + i] == (i % 8 ? 0xCD : 0x5A);
            Check(correct, "pm: rep stosb honors Cirrus address shift");
        }

        {
            // страницы: 400000h -> 100000h, затем #PF на 800000h
            X86Emitter e(0x7C00);
            EmitEnterPm(e);
            e.Bytes({ 0x0F, 0x01, 0x1D }); e.Abs32("idtr");     // lidt
            e.Byte(0xBF); e.Dword(0x20000);
            e.Bytes({ 0x31, 0xC0 });
            e.Byte(0xB9); e.Dword(3 * 1024);
            e.Bytes({ 0xF3, 0xAB });                             // очистить 20000..22FFF
            e.Byte(0xBF); e.Dword(0x21000);
            e.Byte(0xB8); e.Dword(3);
            e.Byte(0xB9); e.Dword(1024);
            e.Label("fill");
            e.Byte(0xAB);
            e.Byte(0x05); e.Dword(0x1000);
            e.Byte(0xE2); e.Rel8("fill");
            e.Bytes({ 0xC7, 0x05 }); e.Dword(0x20000); e.Dword(0x21003);
            e.Bytes({ 0xC7, 0x05 }); e.Dword(0x20004); e.Dword(0x22003);
            e.Bytes({ 0xC7, 0x05 }); e.Dword(0x22000); e.Dword(0x100003);
            e.Byte(0xB8); e.Dword(0x20000);
            e.Bytes({ 0x0F, 0x22, 0xD8 });
            e.Bytes({ 0x0F, 0x20, 0xC0 });
            e.Byte(0x0D); e.Dword(0x80000000);
            e.Bytes({ 0x0F, 0x22, 0xC0 });
            e.Byte(0xB8); e.Dword(0x11223344);
            e.Byte(0xA3); e.Dword(0x400000);                     // mov [400000h], eax
            e.Byte(0xA3); e.Dword(0x800000);                     // #PF
            e.Byte(0xF4);
            e.Label("pf");
            e.Bytes({ 0x0F, 0x20, 0xD3 });                       // mov ebx, cr2
            e.Bytes({ 0x89, 0x1D }); e.Dword(0x4F8);             // mov [4F8h], ebx
            e.Byte(0x5B);                                        // pop ebx (код ошибки)
            e.Bytes({ 0x89, 0x1D }); e.Dword(0x4FC);
            EmitMark32(e);
            EmitGdt(e);
            e.Label("tss"); e.Label("tss2");
            e.Align(8);
            e.Label("idt");
            for (int i = 0; i < 15; i++)
            {
                EmitGate(e, "pf", 0);
            }
            e.Label("idtr"); e.Word(15 * 8 - 1); e.Abs32("idt");
            e.Finish();
            LoadReal(*m, e);
            RunSteps(*m);
            uint32_t phys, cr2, err;
            std::memcpy(&phys, m->ram + 0x100000, 4);
            std::memcpy(&cr2, m->ram + 0x4F8, 4);
            std::memcpy(&err, m->ram + 0x4FC, 4);
            Check(phys == 0x11223344, "paging: linear 400000h maps to physical 100000h");
            Check(cr2 == 0x800000 && err == 2, "paging: #PF with CR2 and error code"); if (cr2 != 0x800000) Dump(*m);
        }

        {
            // кольцо 3 -> INT 30h через шлюз DPL 3, стек из TSS
            X86Emitter e(0x7C00);
            EmitEnterPm(e);
            e.Bytes({ 0x0F, 0x01, 0x1D }); e.Abs32("idtr");
            e.Bytes({ 0x66, 0xB8, 0x28, 0x00, 0x0F, 0x00, 0xD8 });  // mov ax,28h; ltr ax
            e.Bytes({ 0x6A, 0x23 });                             // push 23h (ss)
            e.Bytes({ 0x68 }); e.Dword(0x6000);                  // push 6000h (esp)
            e.Bytes({ 0x6A, 0x02 });                             // push 2 (eflags)
            e.Bytes({ 0x6A, 0x1B });                             // push 1Bh (cs)
            e.Byte(0x68); e.Abs32("ring3");                      // push ring3
            e.Byte(0xCF);                                        // iretd
            e.Label("ring3");
            e.Byte(0xB8); e.Dword(0x1337);
            e.Bytes({ 0xCD, 0x30 });
            e.Byte(0xF4);
            e.Label("h30");
            e.Bytes({ 0x66, 0xBB, 0x10, 0x00, 0x8E, 0xDB });     // mov bx,10h; mov ds,bx
            e.Bytes({ 0x89, 0x25 }); e.Dword(0x4F4);             // mov [4F4h], esp
            e.Bytes({ 0x8B, 0x5C, 0x24, 0x04 });                 // mov ebx,[esp+4]
            e.Bytes({ 0x89, 0x1D }); e.Dword(0x4F8);
            EmitMark32(e);
            EmitGdt(e);
            e.Align(4);
            e.Label("tss");
            e.Dword(0); e.Dword(0x9000); e.Dword(0x10);
            e.Fill(e.Address("tss") + 0x66);
            e.Word(0x68);
            e.Label("tss2");
            e.Align(8);
            e.Label("idt");
            for (int i = 0; i < 0x31; i++)
            {
                EmitGate(e, "h30", i == 0x30 ? 3 : 0);
            }
            e.Label("idtr"); e.Word(0x31 * 8 - 1); e.Abs32("idt");
            e.Finish();
            LoadReal(*m, e);
            RunSteps(*m);
            uint32_t esp, cs;
            std::memcpy(&esp, m->ram + 0x4F4, 4);
            std::memcpy(&cs, m->ram + 0x4F8, 4);
            Check(esp == 0x9000 - 20 && cs == 0x1B && m->cpu.r[PcCpu::EAX] == 0x1337, "pm: ring 3 -> ring 0 via gate and TSS stack"); if (cs != 0x1B) Dump(*m);
        }

        {
            // V86: INT в V86 при IOPL 0 даёт #GP, в кадре стоит VM
            X86Emitter e(0x7C00);
            EmitEnterPm(e);
            e.Bytes({ 0x0F, 0x01, 0x1D }); e.Abs32("idtr");
            e.Bytes({ 0x66, 0xB8, 0x28, 0x00, 0x0F, 0x00, 0xD8 });
            e.Bytes({ 0x6A, 0x00, 0x6A, 0x00, 0x6A, 0x00, 0x6A, 0x00 });   // gs fs ds es
            e.Bytes({ 0x6A, 0x00 });                             // ss
            e.Byte(0x68); e.Dword(0x7000);                       // esp
            e.Byte(0x68); e.Dword(0x00020002);                   // eflags (VM)
            e.Byte(0x68); e.Dword(0x0800);                       // cs
            e.Bytes({ 0x6A, 0x00 });                             // eip
            e.Byte(0xCF);
            e.Label("gp");
            e.Bytes({ 0x66, 0xBB, 0x10, 0x00, 0x8E, 0xDB });     // mov bx,10h; mov ds,bx
            e.Bytes({ 0x8B, 0x5C, 0x24, 0x0C });                 // mov ebx,[esp+12] (eflags)
            e.Bytes({ 0x89, 0x1D }); e.Dword(0x4F4);
            e.Bytes({ 0x8B, 0x5C, 0x24, 0x08 });                 // mov ebx,[esp+8] (cs)
            e.Bytes({ 0x89, 0x1D }); e.Dword(0x4F8);
            EmitMark32(e);
            EmitGdt(e);
            e.Align(4);
            e.Label("tss");
            e.Dword(0); e.Dword(0x9000); e.Dword(0x10);
            e.Fill(e.Address("tss") + 0x66);
            e.Word(0x68);
            e.Label("tss2");
            e.Align(8);
            e.Label("idt");
            for (int i = 0; i < 14; i++)
            {
                EmitGate(e, "gp", 0);
            }
            e.Label("idtr"); e.Word(14 * 8 - 1); e.Abs32("idt");
            e.Fill(0x8000);
            e.Bytes({ 0xB8, 0x55, 0x55, 0xCD, 0x21, 0xF4 });     // V86: mov ax,5555h; int 21h
            e.Finish();
            LoadReal(*m, e);
            RunSteps(*m);
            uint32_t flags, cs;
            std::memcpy(&flags, m->ram + 0x4F4, 4);
            std::memcpy(&cs, m->ram + 0x4F8, 4);
            Check((flags & 0x20000) && cs == 0x0800 && m->cpu.Reg16(PcCpu::EAX) == 0x5555, "v86: INT with IOPL 0 traps to #GP"); if (cs != 0x0800) Dump(*m);
        }

        {
            // переключение задач: JMP на TSS2
            X86Emitter e(0x7C00);
            EmitEnterPm(e);
            e.Bytes({ 0x66, 0xB8, 0x28, 0x00, 0x0F, 0x00, 0xD8 });
            e.Bytes({ 0xEA, 0x00, 0x00, 0x00, 0x00, 0x30, 0x00 });   // jmp 30h:0
            e.Byte(0xF4);
            e.Label("task2");
            e.Byte(0xB8); e.Dword(0xABCD);
            e.Byte(0xA3); e.Dword(0x4F4);
            EmitMark32(e);
            EmitGdt(e);
            e.Align(4);
            e.Label("tss");
            e.Fill(e.Address("tss") + 0x68);
            e.Label("tss2");
            e.Dword(0); e.Dword(0x9000); e.Dword(0x10);
            e.Fill(e.Address("tss2") + 0x20);
            e.Abs32("task2");                                    // EIP
            e.Dword(2);                                          // EFLAGS
            for (int i = 0; i < 8; i++)
            {
                e.Dword(i == 4 ? 0x6800 : 0);
            }
            e.Dword(0x10); e.Dword(0x08); e.Dword(0x10); e.Dword(0x10); e.Dword(0x10); e.Dword(0x10);
            e.Dword(0);
            e.Word(0); e.Word(0x68);
            e.Finish();
            LoadReal(*m, e);
            RunSteps(*m);
            uint32_t v;
            std::memcpy(&v, m->ram + 0x4F4, 4);
            Check(v == 0xABCD && m->cpu.tr.sel == 0x30 && (m->cpu.cr0 & PcCpu::Cr0TS), "pm: hardware task switch"); if (v != 0xABCD) Dump(*m);
        }
    }


    // ---------------- сопроцессор x87 ----------------

    void TestFpu()
    {
        auto m = NewMachine();

        auto readDouble = [&](uint32_t a)
        {
            double d;
            std::memcpy(&d, m->ram + a, 8);
            return d;
        };

        {
            X86Emitter e(0x7C00);
            e.Bytes({ 0xDB, 0xE3 });                     // fninit
            e.Bytes({ 0xD9, 0xE8, 0xD9, 0xE8 });         // fld1; fld1
            e.Bytes({ 0xDE, 0xC1 });                     // faddp
            e.Bytes({ 0xDF, 0x1E, 0x00, 0x05 });         // fistp word [500h]
            e.Byte(0xF4);
            LoadReal(*m, e);
            RunSteps(*m);
            Check(m->ram[0x500] == 2 && m->ram[0x501] == 0 && m->cpu.fpu.top == 0, "fpu: fld1 + fld1 = 2 (fistp)");
        }

        {
            double two = 2.0;
            std::memcpy(m->ram + 0x600, &two, 8);
            X86Emitter e(0x7C00);
            e.Bytes({ 0xDB, 0xE3 });
            e.Bytes({ 0xDD, 0x06, 0x00, 0x06 });         // fld qword [600h]
            e.Bytes({ 0xD9, 0xFA });                     // fsqrt
            e.Bytes({ 0xDD, 0x1E, 0x08, 0x06 });         // fstp qword [608h]
            e.Byte(0xF4);
            LoadReal(*m, e);
            RunSteps(*m);
            Check(std::fabs(readDouble(0x608) - 1.41421356237) < 1e-9, "fpu: fsqrt(2)");
        }

        {
            X86Emitter e(0x7C00);
            e.Bytes({ 0xDB, 0xE3 });
            e.Bytes({ 0xD9, 0xE8, 0xD9, 0xEE });         // fld1; fldz
            e.Bytes({ 0xDE, 0xD9 });                     // fcompp (0 < 1)
            e.Bytes({ 0xDF, 0xE0 });                     // fnstsw ax
            e.Byte(0x9E);                                // sahf
            e.Byte(0xF4);
            LoadReal(*m, e);
            RunSteps(*m);
            Check((m->cpu.Reg16(PcCpu::EAX) & 0x4500) == 0x0100 && m->cpu.Flag(PcCpu::FlagCF), "fpu: fcompp + fnstsw ax + sahf");
        }

        {
            int32_t a = -7;
            int32_t b = 6;
            std::memcpy(m->ram + 0x700, &a, 4);
            std::memcpy(m->ram + 0x704, &b, 4);
            X86Emitter e(0x7C00);
            e.Bytes({ 0xDB, 0xE3 });
            e.Bytes({ 0xDB, 0x06, 0x00, 0x07 });         // fild dword [700h]
            e.Bytes({ 0xDA, 0x0E, 0x04, 0x07 });         // fimul dword [704h]
            e.Bytes({ 0xDB, 0x1E, 0x08, 0x07 });         // fistp dword [708h]
            e.Byte(0xF4);
            LoadReal(*m, e);
            RunSteps(*m);
            int32_t r;
            std::memcpy(&r, m->ram + 0x708, 4);
            Check(r == -42, "fpu: fild / fimul / fistp (-7 * 6)");
        }

        {
            X86Emitter e(0x7C00);
            e.Bytes({ 0xDB, 0xE3 });
            e.Bytes({ 0xD9, 0xEB });                     // fldpi
            e.Bytes({ 0xDB, 0x3E, 0x00, 0x08 });         // fstp tbyte [800h]
            e.Bytes({ 0xDB, 0x2E, 0x00, 0x08 });         // fld tbyte [800h]
            e.Bytes({ 0xDD, 0x1E, 0x10, 0x08 });         // fstp qword [810h]
            e.Byte(0xF4);
            LoadReal(*m, e);
            RunSteps(*m);
            uint16_t exp80;
            std::memcpy(&exp80, m->ram + 0x808, 2);
            Check(std::fabs(readDouble(0x810) - 3.14159265358979) < 1e-12 && exp80 == 0x4000, "fpu: 80-bit store/load of pi");
        }

        {
            X86Emitter e(0x7C00);
            e.Bytes({ 0xDB, 0xE3 });
            e.Bytes({ 0xD9, 0xE8 });                     // fld1
            e.Bytes({ 0xDD, 0x36, 0x00, 0x09 });         // fnsave [900h]
            e.Bytes({ 0xDD, 0x26, 0x00, 0x09 });         // frstor [900h]
            e.Bytes({ 0xDF, 0x1E, 0x00, 0x05 });         // fistp word [500h]
            e.Byte(0xF4);
            LoadReal(*m, e);
            RunSteps(*m);
            Check(m->ram[0x500] == 1 && m->cpu.fpu.top == 0 && m->ram[0x900] == 0x7F, "fpu: fnsave / frstor");
        }

        {
            X86Emitter e(0x7C00);
            e.Bytes({ 0xDB, 0xE3 });
            e.Bytes({ 0xD9, 0xE8, 0xD9, 0xEE });         // fld1; fldz
            e.Bytes({ 0xDE, 0xF9 });                     // fdivp: 1 / 0
            e.Bytes({ 0xDD, 0x1E, 0x18, 0x06 });         // fstp qword [618h]
            e.Bytes({ 0xDF, 0xE0 });                     // fnstsw ax
            e.Byte(0xF4);
            LoadReal(*m, e);
            RunSteps(*m);
            Check(std::isinf(readDouble(0x618)) && (m->cpu.Reg16(PcCpu::EAX) & 0x04), "fpu: masked divide by zero gives infinity");
        }

        {
            X86Emitter e(0x7C00);
            e.Bytes({ 0xDB, 0xE3 });
            e.Bytes({ 0xD9, 0xEE });                     // fldz
            e.Bytes({ 0xD9, 0xFB });                     // fsincos -> ST0 = cos, ST1 = sin
            e.Bytes({ 0xDF, 0x1E, 0x00, 0x05 });         // fistp word [500h] (cos 0 = 1)
            e.Bytes({ 0xDF, 0x1E, 0x02, 0x05 });         // fistp word [502h] (sin 0 = 0)
            e.Bytes({ 0xD9, 0xE8, 0xD9, 0xEE });         // fld1; fldz
            e.Bytes({ 0xDB, 0xF1 });                     // fcomi st0, st1 (0 < 1)
            e.Byte(0xF4);
            LoadReal(*m, e);
            RunSteps(*m);
            Check(m->ram[0x500] == 1 && m->ram[0x502] == 0 && m->cpu.Flag(PcCpu::FlagCF) && !m->cpu.Flag(PcCpu::FlagZF), "fpu: fsincos and fcomi");
        }

        {
            X86Emitter e(0x7C00);
            e.Bytes({ 0x66, 0xB8, 0x01, 0x00, 0x00, 0x00, 0x0F, 0xA2, 0xF4 });
            LoadReal(*m, e);
            RunSteps(*m);
            Check((m->cpu.r[PcCpu::EDX] & 1) != 0, "fpu: CPUID reports FPU");
        }

        {
            // EM = 1 -> #NM (вектор 7)
            X86Emitter e(0x7C00);
            e.Bytes({ 0xC7, 0x06, 0x1C, 0x00, 0x00, 0x7E });
            e.Bytes({ 0xC7, 0x06, 0x1E, 0x00, 0x00, 0x00 });
            e.Bytes({ 0x0F, 0x20, 0xC0, 0x0C, 0x04, 0x0F, 0x22, 0xC0 });   // cr0 |= EM
            e.Bytes({ 0xD9, 0xE8, 0xF4 });
            e.Fill(0x7E00);
            e.Bytes({ 0xB8, 0x07, 0x07, 0xF4 });
            LoadReal(*m, e);
            RunSteps(*m);
            Check(m->cpu.Reg16(PcCpu::EAX) == 0x0707, "fpu: CR0.EM raises #NM");
        }
    }


    // ---------------- VGA ----------------

    void TestVga()
    {
        auto m = NewMachine();

        std::vector<uint32_t> pixels((size_t)PcMaxFrameWidth * PcMaxFrameHeight);

        {
            // режим 12h; запись 0xFF в A000:0000 во все плоскости; чтение плоскости 2
            X86Emitter e(0x7C00);
            e.Bytes({ 0xB8, 0x12, 0x00, 0xCD, 0x10 });           // mov ax,12h; int 10h
            e.Bytes({ 0xB8, 0x00, 0xA0, 0x8E, 0xC0 });           // es = A000h
            e.Bytes({ 0x26, 0xC6, 0x06, 0x00, 0x00, 0xFF });     // mov byte es:[0], FFh
            e.Bytes({ 0xBA, 0xCE, 0x03, 0xB8, 0x04, 0x02, 0xEF }); // GC[4] = 2 (read map 2)
            e.Bytes({ 0x26, 0xA0, 0x00, 0x00 });                 // mov al, es:[0]
            EmitMark16(e);
            LoadReal(*m, e);
            RunUntilMark(*m, 1000);
            Check(m->vga.mode == 0x12 && m->vga.Planar() && m->cpu.Reg8(0) == 0xFF &&
                m->vga.planes[0][0] == 0xFF && m->vga.planes[3][0] == 0xFF, "vga: mode 12h planar write mode 0");
        }

        {
            X86Emitter e(0x7C00);
            e.Bytes({ 0xB8, 0x12, 0x00, 0xCD, 0x10 });
            e.Bytes({ 0xB8, 0x05, 0x0C, 0xB7, 0x00, 0xB9, 0x03, 0x00, 0xBA, 0x00, 0x00, 0xCD, 0x10 });  // pixel (3,0) = 5
            e.Bytes({ 0xB4, 0x0D, 0xB9, 0x03, 0x00, 0xBA, 0x00, 0x00, 0xCD, 0x10 });                    // read pixel
            EmitMark16(e);
            LoadReal(*m, e);
            RunUntilMark(*m, 1000);
            int w = 0, h = 0;
            RenderPcScreen(*m, pixels.data(), w, h, true);
            Check(m->cpu.Reg8(0) == 5 && m->vga.planes[0][0] == 0x10 && m->vga.planes[1][0] == 0 && m->vga.planes[2][0] == 0x10,
                "vga: INT 10h put/get pixel in mode 12h");
            Check(w == 640 && h == 480 && pixels[3] == 0xFFAA00AA && pixels[2] == 0xFF000000, "vga: mode 12h frame 640x480 with palette");
        }

        {
            // INT 10h AX=1002h: свои регистры палитры (как у VGA-драйвера Windows), цвет 1 -> красный
            X86Emitter e(0x7C00);
            e.Bytes({ 0xB8, 0x12, 0x00, 0xCD, 0x10 });
            e.Bytes({ 0x31, 0xC0, 0x8E, 0xC0, 0xBA }); e.Abs16("pal");                                  // es = 0, dx = pal
            e.Bytes({ 0xB8, 0x02, 0x10, 0xCD, 0x10 });                                                  // ax = 1002h
            e.Bytes({ 0xB8, 0x01, 0x0C, 0xB7, 0x00, 0xB9, 0x03, 0x00, 0xBA, 0x00, 0x00, 0xCD, 0x10 });  // pixel (3,0) = 1
            EmitMark16(e);
            e.Label("pal");
            e.Bytes({ 0x00, 0x04, 0x02, 0x06, 0x01, 0x05, 0x03, 0x07, 0x38, 0x3C, 0x3A, 0x3E, 0x39, 0x3D, 0x3B, 0x3F, 0x07 });
            e.Finish();
            LoadReal(*m, e);
            RunUntilMark(*m, 1000);
            int w = 0, h = 0;
            RenderPcScreen(*m, pixels.data(), w, h, true);
            Check(m->vga.attr[1] == 0x04 && m->vga.attr[4] == 0x01 && m->vga.attr[0x11] == 0x07 && pixels[3] == 0xFFAA0000,
                "vga: INT 10h AX=1002h sets all palette registers");
        }

        {
            // свой шрифт через порты (как текстовая установка Windows XP с кириллицей): символ 41h — сплошной блок
            X86Emitter e(0x7C00);
            e.Bytes({ 0xB8, 0x03, 0x00, 0xCD, 0x10 });                               // режим 3
            e.Bytes({ 0xBA, 0xC4, 0x03, 0xB8, 0x02, 0x04, 0xEF, 0xB8, 0x04, 0x07, 0xEF });   // SEQ2 = 4, SEQ4 = 7
            e.Bytes({ 0xBA, 0xCE, 0x03, 0xB8, 0x04, 0x02, 0xEF, 0xB8, 0x05, 0x00, 0xEF, 0xB8, 0x06, 0x04, 0xEF });  // GC4 = 2, GC5 = 0, GC6 = 4
            e.Bytes({ 0xB8, 0x00, 0xA0, 0x8E, 0xC0, 0xBF, 0x20, 0x08 });             // es:di = A000:0820 (41h * 32)
            e.Bytes({ 0xB0, 0xFF, 0xB9, 0x10, 0x00, 0xF3, 0xAA });                   // 16 байт FFh
            e.Bytes({ 0xBA, 0xC4, 0x03, 0xB8, 0x02, 0x03, 0xEF, 0xB8, 0x04, 0x03, 0xEF });   // назад: SEQ2 = 3, SEQ4 = 3
            e.Bytes({ 0xBA, 0xCE, 0x03, 0xB8, 0x04, 0x00, 0xEF, 0xB8, 0x05, 0x10, 0xEF, 0xB8, 0x06, 0x0E, 0xEF });
            e.Bytes({ 0xB8, 0x00, 0xB8, 0x8E, 0xC0, 0x26, 0xC7, 0x06, 0x00, 0x00, 0x41, 0x07 });   // B800:0 = 'A', 07h
            EmitMark16(e);
            LoadReal(*m, e);
            RunUntilMark(*m, 1000);
            int w = 0, h = 0;
            RenderPcScreen(*m, pixels.data(), w, h, true);
            bool solid = true;

            for (int y = 0; y < 16; y++)
            {
                for (int x = 0; x < 8; x++)
                {
                    solid = solid && pixels[y * w + x] == pixels[0] && pixels[0] != 0xFF000000;
                }
            }

            Check(solid && m->ram[0xA0820] != 0xFF, "vga: text font loaded by the guest through plane 2 is used on screen");
        }

        {
            // OUTSW используется драйверами VGA для записи набора индекс/данные.
            // В VT-x после него отображение окна A0000 должно обновиться до записи шрифта.
            X86Emitter e(0x7C00);
            e.Bytes({ 0xB8, 0x03, 0x00, 0xCD, 0x10 });
            e.Bytes({ 0xBA, 0xCE, 0x03, 0xB8, 0x04, 0x02, 0xEF,
                0xB8, 0x05, 0x00, 0xEF, 0xB8, 0x06, 0x04, 0xEF });
            e.Bytes({ 0xC7, 0x06, 0x00, 0x60, 0x02, 0x04,
                0xC7, 0x06, 0x02, 0x60, 0x04, 0x04 }); // SEQ2=4, SEQ4=4
            e.Bytes({ 0xBA, 0xC4, 0x03, 0xBE, 0x00, 0x60, 0xB9, 0x02, 0x00, 0xFC, 0xF3, 0x6F });
            e.Bytes({ 0xB8, 0x00, 0xA0, 0x8E, 0xC0, 0x26, 0xC6, 0x06, 0x40, 0x10, 0xA5 });
            EmitMark16(e);
            LoadReal(*m, e);
            RunUntilMark(*m, 1000);
            Check(m->vga.planes[2][0x1040] == 0xA5,
                "vga: OUTSW remaps the font plane before the next memory write");
        }

        {
            // Установщик XP меняет CRTC напрямую: BIOS всё ещё сообщает 80x25/16.
            X86Emitter e(0x7C00);
            e.Bytes({ 0xB8, 0x03, 0x00, 0xCD, 0x10 });
            e.Bytes({ 0xBA, 0xD4, 0x03, 0xB8, 0x09, 0x47, 0xEF }); // 8 строк на символ
            EmitMark16(e);
            LoadReal(*m, e);
            RunUntilMark(*m, 1000);
            m->vga.planes[2][0x41 * 32 + 7] = 0xFF;
            m->ram[0xB8000 + 49 * 160] = 0x41;
            m->ram[0xB8000 + 49 * 160 + 1] = 0x07;
            m->vga.crtc[0x0A] |= 0x20;
            int w = 0, h = 0;
            RenderPcScreen(*m, pixels.data(), w, h, true);
            Check(m->vga.charHeight == 16 && w == 640 && h == 400 && pixels[399 * w] == 0xFFAAAAAA,
                "vga: direct CRTC 8x8 font shows row 50 without a BIOS mode change");
        }

        {
            // режим записи 2, маска бита 80h: точка 8 цветом 9
            X86Emitter e(0x7C00);
            e.Bytes({ 0xB8, 0x12, 0x00, 0xCD, 0x10 });
            e.Bytes({ 0xBA, 0xCE, 0x03 });
            e.Bytes({ 0xB8, 0x05, 0x02, 0xEF });                 // GC[5] = 2
            e.Bytes({ 0xB8, 0x08, 0x80, 0xEF });                 // GC[8] = 80h
            e.Bytes({ 0xB8, 0x00, 0xA0, 0x8E, 0xC0 });
            e.Bytes({ 0x26, 0xA0, 0x01, 0x00 });                 // загрузить защёлки
            e.Bytes({ 0xB0, 0x09, 0x26, 0xA2, 0x01, 0x00 });     // mov es:[1], 9
            EmitMark16(e);
            LoadReal(*m, e);
            RunUntilMark(*m, 1000);
            Check(m->vga.planes[0][1] == 0x80 && m->vga.planes[3][1] == 0x80 && m->vga.planes[1][1] == 0, "vga: write mode 2 with bit mask");
        }

        {
            // текст телетайпом в режиме 12h рисуется в плоскостях
            X86Emitter e(0x7C00);
            e.Bytes({ 0xB8, 0x12, 0x00, 0xCD, 0x10 });
            e.Bytes({ 0xB8, 0x41, 0x0E, 0xBB, 0x0F, 0x00, 0xCD, 0x10 });   // 'A' цветом 15
            EmitMark16(e);
            LoadReal(*m, e);
            RunUntilMark(*m, 1000);
            bool drawn = false;
            for (int y = 0; y < 16; y++)
            {
                drawn = drawn || m->vga.planes[0][y * 80] != 0;
            }
            Check(drawn && m->ram[0x450] == 1, "vga: teletype in mode 12h");
        }

        {
            X86Emitter e(0x7C00);
            e.Bytes({ 0xB8, 0x13, 0x00, 0xCD, 0x10 });
            e.Bytes({ 0xB8, 0x04, 0x0C, 0xB9, 0x0A, 0x00, 0xBA, 0x02, 0x00, 0xCD, 0x10 });  // (10,2) = 4
            EmitMark16(e);
            LoadReal(*m, e);
            RunUntilMark(*m, 1000);
            int w = 0, h = 0;
            RenderPcScreen(*m, pixels.data(), w, h, true);
            Check(w == 320 && h == 200 && m->ram[0xA0000 + 2 * 320 + 10] == 4 && pixels[2 * 320 + 10] == 0xFFAA0000, "vga: mode 13h still linear");
        }

        {
            X86Emitter e(0x7C00);
            e.Bytes({ 0xB8, 0x03, 0x00, 0xCD, 0x10 });
            EmitMark16(e);
            LoadReal(*m, e);
            RunUntilMark(*m, 1000);
            int w = 0, h = 0;
            RenderPcScreen(*m, pixels.data(), w, h, true);
            Check(w == 640 && h == 400 && !m->vga.Planar(), "vga: back to text mode 3");
        }

        {
            // VBE: сведения, режим 800x600x32 с линейным буфером, точка из защищённого режима
            X86Emitter e(0x7C00);
            e.Bytes({ 0xB8, 0x00, 0x4F, 0xBF, 0x00, 0x06, 0xCD, 0x10 });   // 4F00h -> 0000:0600
            e.Bytes({ 0xA3, 0xF2, 0x04 });                               // [4F2h] = AX
            e.Bytes({ 0xB8, 0x01, 0x4F, 0xB9, 0x15, 0x01, 0xBF, 0x00, 0x08, 0xCD, 0x10 });   // 4F01h режим 115h -> 0800h
            e.Bytes({ 0xB8, 0x02, 0x4F, 0xBB, 0x15, 0x41, 0xCD, 0x10 }); // 4F02h: 4115h (LFB)
            EmitEnterPm(e);
            e.Bytes({ 0xC7, 0x05 }); e.Dword(0xE0000000 + 10 * 3200 + 5 * 4); e.Dword(0x00FF8000);
            EmitMark32(e);
            EmitGdt(e);
            e.Label("tss"); e.Label("tss2");
            e.Finish();
            LoadReal(*m, e);
            RunUntilMark(*m, 2000);
            uint32_t phys;
            std::memcpy(&phys, m->ram + 0x800 + 40, 4);
            int w = 0, h = 0;
            RenderPcScreen(*m, pixels.data(), w, h, true);
            Check(std::memcmp(m->ram + 0x600, "VESA", 4) == 0 && m->ram[0x4F2] == 0x4F && m->ram[0x4F3] == 0x00 &&
                phys == 0xE0000000, "vesa: controller and mode information");
            Check(w == 800 && h == 600 && pixels[10 * 800 + 5] == 0xFFFF8000, "vesa: 800x600x32 linear frame buffer");
        }
    }


    // ---------------- VHD, CD-ROM, мышь ----------------

    // ISO с загрузкой El Torito: boot record в секторе 17, каталог в 18, образ в 20
    std::vector<uint8_t> BuildIso(const std::vector<uint8_t>& bootImage, uint8_t media, uint16_t loadCount)
    {
        uint32_t imageSectors = (uint32_t)((bootImage.size() + 2047) / 2048);

        std::vector<uint8_t> iso((size_t)(24 + imageSectors + 8) * 2048, 0);

        uint8_t* brvd = &iso[17 * 2048];

        brvd[0] = 0;
        std::memcpy(brvd + 1, "CD001", 5);
        brvd[6] = 1;
        std::memcpy(brvd + 7, "EL TORITO SPECIFICATION", 23);
        brvd[0x47] = 18;

        uint8_t* catalog = &iso[18 * 2048];

        catalog[0] = 1;
        catalog[0x1E] = 0x55;
        catalog[0x1F] = 0xAA;

        // контрольная сумма слов проверочной записи = 0
        uint16_t sum = 0;

        for (int i = 0; i < 32; i += 2)
        {
            sum = (uint16_t)(sum + (catalog[i] | (catalog[i + 1] << 8)));
        }

        uint16_t fix = (uint16_t)(0x10000 - sum);

        catalog[0x1C] = (uint8_t)fix;
        catalog[0x1D] = (uint8_t)(fix >> 8);

        uint8_t* entry = catalog + 32;

        entry[0] = 0x88;
        entry[1] = media;
        entry[6] = (uint8_t)loadCount;
        entry[7] = (uint8_t)(loadCount >> 8);
        entry[8] = 20;

        std::memcpy(&iso[20 * 2048], bootImage.data(), bootImage.size());

        // узнаваемые данные в секторе 21 + imageSectors
        for (int i = 0; i < 2048; i++)
        {
            iso[(size_t)(20 + imageSectors + 1) * 2048 + i] = (uint8_t)(i * 3 + 1);
        }

        return iso;
    }


    void TestStorage()
    {
        // динамический VHD: запись, повторное открытие, чтение
        {
            std::string path = TempFile("dimobox_test.vhd");

            bool created = CreateVhdDisk(path, 8);

            uint64_t before = std::filesystem::file_size(path);

            bool ok = false;
            bool zeros = false;
            bool typeOk = false;

            {
                PcDisk disk;

                if (created && disk.Open(path, false))
                {
                    typeOk = disk.format == PcDisk::Format::VhdDynamic && disk.sectors == 16384;

                    uint8_t data[512];

                    for (int i = 0; i < 512; i++)
                    {
                        data[i] = (uint8_t)(i ^ 0xA5);
                    }

                    disk.Write(100, 1, data);
                }
            }

            {
                PcDisk disk;

                if (disk.Open(path, false))
                {
                    uint8_t back[512];
                    uint8_t empty[512];

                    disk.Read(100, 1, back);
                    disk.Read(5000, 1, empty);

                    ok = true;

                    for (int i = 0; i < 512; i++)
                    {
                        ok = ok && back[i] == (uint8_t)(i ^ 0xA5);
                    }

                    zeros = true;

                    for (int i = 0; i < 512; i++)
                    {
                        zeros = zeros && empty[i] == 0;
                    }
                }
            }

            uint64_t after = std::filesystem::file_size(path);

            Check(typeOk, "vhd: dynamic image created and opened (8 MB)");
            Check(ok && zeros && after == before + 2 * 1024 * 1024 + 512, "vhd: block allocated on write, data survives reopen");

            std::filesystem::remove(path);
        }

        // фиксированный VHD: данные и подвал в конце
        {
            std::string path = TempFile("dimobox_fixed.vhd");

            std::vector<uint8_t> file(1024 * 1024 + 512, 0);

            uint8_t* footer = &file[1024 * 1024];

            std::memcpy(footer, "conectix", 8);
            footer[51] = 0x10;          // текущий размер 1 МБ (big-endian, байт 48..55)
            footer[63] = 2;             // фиксированный

            for (int i = 0; i < 512; i++)
            {
                file[7 * 512 + i] = (uint8_t)(255 - (i & 0xFF));
            }

            WriteFile(path, file);

            PcDisk disk;
            uint8_t back[512] = {};

            bool opened = disk.Open(path, false);

            disk.Read(7, 1, back);
            disk.Close();

            Check(opened && back[0] == 255 && back[10] == 245, "vhd: fixed image read");

            std::filesystem::remove(path);
        }

        // ATAPI: IDENTIFY PACKET и READ(10) через порты 170h
        {
            std::vector<uint8_t> image(512, 0);
            std::vector<uint8_t> iso = BuildIso(image, 0, 1);

            std::string path = TempFile("dimobox_test.iso");

            WriteFile(path, iso);

            PcConfig cfg;

            cfg.ramMb = 16;
            cfg.cdrom = path;
            cfg.postDelayMs = 0;

            auto m = std::make_unique<PcMachine>(cfg);

            m->PowerOn();

            X86Emitter e(0x7C00);
            e.Bytes({ 0xBA, 0x76, 0x01, 0xB0, 0x02, 0xEE });     // 376h = 2: без прерываний (nIEN)
            // ATA IDENTIFY на CD: отказ и подпись 14h EBh
            e.Bytes({ 0xBA, 0x76, 0x01, 0xB0, 0xA0, 0xEE });     // 176h = A0 (ведущий)
            e.Bytes({ 0xBA, 0x77, 0x01, 0xB0, 0xEC, 0xEE });     // IDENTIFY DEVICE
            e.Bytes({ 0xBA, 0x74, 0x01, 0xEC, 0xA2, 0x00, 0x05 });   // [500h] = cylLow
            e.Bytes({ 0xBA, 0x75, 0x01, 0xEC, 0xA2, 0x01, 0x05 });   // [501h] = cylHigh
            // IDENTIFY PACKET DEVICE
            e.Bytes({ 0xBA, 0x77, 0x01, 0xB0, 0xA1, 0xEE });
            e.Label("w1");
            e.Bytes({ 0xEC, 0xA8, 0x08 });
            e.Byte(0x74); e.Rel8("w1");
            e.Bytes({ 0xBA, 0x70, 0x01, 0xBF, 0x00, 0x06, 0xB9, 0x00, 0x01, 0xFC, 0xF3, 0x6D });   // rep insw -> 600h
            // PACKET READ(10)
            e.Bytes({ 0xBA, 0x74, 0x01, 0xB0, 0x00, 0xEE });     // byte count 0800h
            e.Bytes({ 0xBA, 0x75, 0x01, 0xB0, 0x08, 0xEE });
            e.Bytes({ 0xBA, 0x77, 0x01, 0xB0, 0xA0, 0xEE });     // PACKET
            e.Label("w2");
            e.Bytes({ 0xEC, 0xA8, 0x08 });
            e.Byte(0x74); e.Rel8("w2");
            e.Bytes({ 0xBA, 0x70, 0x01 });
            e.Byte(0xBE); e.Abs16("cdb");
            e.Bytes({ 0xB9, 0x06, 0x00, 0xF3, 0x6F });           // rep outsw (12 байт)
            e.Bytes({ 0xBA, 0x77, 0x01 });
            e.Label("w3");
            e.Bytes({ 0xEC, 0xA8, 0x08 });
            e.Byte(0x74); e.Rel8("w3");
            e.Bytes({ 0xBA, 0x70, 0x01, 0xBF, 0x00, 0x20, 0xB9, 0x00, 0x04, 0xF3, 0x6D });   // 2048 байт -> 2000h
            e.Bytes({ 0xBA, 0x77, 0x01, 0xEC, 0xA2, 0x02, 0x05 });   // [502h] = статус в конце
            e.Byte(0xF4);
            e.Label("cdb");
            e.Bytes({ 0x28, 0, 0, 0, 0, 22, 0, 0, 1, 0, 0, 0 });
            e.Finish();
            LoadReal(*m, e);
            RunSteps(*m, 400000);

            uint16_t word0;

            std::memcpy(&word0, m->ram + 0x600, 2);

            Check(m->ram[0x500] == 0x14 && m->ram[0x501] == 0xEB, "atapi: ATA IDENTIFY aborted with ATAPI signature");
            Check(word0 == 0x85C0, "atapi: IDENTIFY PACKET DEVICE");
            Check(std::memcmp(m->ram + 0x2000, &iso[22 * 2048], 2048) == 0 && (m->ram[0x502] & 0x88) == 0, "atapi: PACKET READ(10) of one 2048-byte sector");

            m.reset();

            std::filesystem::remove(path);
        }

        // загрузка с ISO без эмуляции: DL = E0h, чтение через INT 13h AH=42h
        {
            X86Emitter b(0x7C00);
            b.Bytes({ 0x88, 0x16, 0xF1, 0x04 });                 // mov [4F1h], dl
            b.Bytes({ 0xB4, 0x42 });
            b.Byte(0xBE); b.Abs16("dap");
            b.Bytes({ 0xCD, 0x13 });
            b.Bytes({ 0xC6, 0x06, 0xF0, 0x04, 0x01, 0xFA, 0xF4 });
            b.Label("dap");
            b.Bytes({ 0x10, 0, 1, 0, 0x00, 0x30, 0, 0, 22, 0, 0, 0, 0, 0, 0, 0 });   // LBA 22 -> 0000:3000
            b.Finish();
            b.code.resize(2048, 0);

            std::vector<uint8_t> iso = BuildIso(b.code, 0, 4);
            std::string path = TempFile("dimobox_boot.iso");

            WriteFile(path, iso);

            PcConfig cfg;

            cfg.ramMb = 16;
            cfg.cdrom = path;
            cfg.bootFirst = "cd";
            cfg.postDelayMs = 0;

            auto m = std::make_unique<PcMachine>(cfg);

            m->PowerOn();

            bool done = RunUntilMark(*m, 2000);

            Check(done && m->ram[0x4F1] == 0xE0 && std::memcmp(m->ram + 0x3000, &iso[22 * 2048], 2048) == 0,
                "eltorito: boot from ISO (no emulation) and INT 13h AH=42h read");

            m.reset();

            std::filesystem::remove(path);
        }

        // загрузка с ISO с эмуляцией дискеты 1.44 МБ
        {
            std::vector<uint8_t> floppy(1474560, 0);

            X86Emitter b(0x7C00);
            b.Bytes({ 0x88, 0x16, 0xF1, 0x04 });                 // mov [4F1h], dl
            b.Bytes({ 0xB8, 0x01, 0x02, 0xB9, 0x02, 0x00, 0xB6, 0x00, 0xBB, 0x00, 0x30, 0xCD, 0x13 });  // сектор 2 -> 3000h
            b.Bytes({ 0xC6, 0x06, 0xF0, 0x04, 0x01, 0xFA, 0xF4 });
            b.Finish();

            std::copy(b.code.begin(), b.code.end(), floppy.begin());

            for (int i = 0; i < 512; i++)
            {
                floppy[512 + i] = (uint8_t)(i + 7);
            }

            std::vector<uint8_t> iso = BuildIso(floppy, 2, 1);
            std::string path = TempFile("dimobox_emu.iso");

            WriteFile(path, iso);

            PcConfig cfg;

            cfg.ramMb = 16;
            cfg.cdrom = path;
            cfg.bootFirst = "cd";
            cfg.postDelayMs = 0;

            auto m = std::make_unique<PcMachine>(cfg);

            m->PowerOn();

            bool done = RunUntilMark(*m, 2000);

            Check(done && m->ram[0x4F1] == 0x00 && m->ram[0x3000] == 7 && m->ram[0x3001] == 8,
                "eltorito: boot from ISO with 1.44 MB floppy emulation");

            m.reset();

            std::filesystem::remove(path);
        }

        // демо-CD: ISO 9660 + El Torito, внутри демо-дискета
        {
            std::string path = TempFile("dimobox_demo.iso");

            WriteFile(path, BuildPcDemoIso());

            PcConfig cfg;

            cfg.ramMb = 16;
            cfg.cdrom = path;
            cfg.bootFirst = "cd";
            cfg.postDelayMs = 0;

            auto m = std::make_unique<PcMachine>(cfg);

            m->PowerOn();

            auto screenHas = [&](const char* text)
            {
                std::string s;

                for (int i = 0; i < 80 * 25; i++)
                {
                    s += (char)m->ram[0xB8000 + i * 2];
                }

                return s.find(text) != std::string::npos;
            };

            auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(3);

            while (!screenHas("16-color test") && std::chrono::steady_clock::now() < limit)
            {
                if (!m->RunSlice(20000))
                {
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
            }

            Check(screenHas("GenuineIntel") && screenHas("31416"), "eltorito: demo CD (ISO) boots and runs the demo");

            m.reset();

            std::filesystem::remove(path);
        }

        // мышь через BIOS (как у DOS-драйверов): C207h обработчик, C200h включить, IRQ12 -> вызов;
        // второй проход — EBDA перенесена в 8000:0 (как делает IO.SYS Windows 9x), старое место затёрто
        for (int relocated = 0; relocated < 2; relocated++)
        {
            auto m = NewMachine();

            if (relocated)
            {
                std::memcpy(m->ram + 0x80000, m->ram + 0x9FC00, 0x400);
                m->ram[0x40E] = 0x00;
                m->ram[0x40F] = 0x80;
                std::memset(m->ram + 0x9FC00, 0x55, 0x400);
            }

            X86Emitter e(0x7C00);
            e.Bytes({ 0x31, 0xC0, 0x8E, 0xC0 });                 // es = 0
            e.Byte(0xBB); e.Abs16("handler");                    // mov bx, handler
            e.Bytes({ 0xB8, 0x07, 0xC2, 0xCD, 0x15 });           // C207h
            e.Bytes({ 0xB8, 0x00, 0xC2, 0xB7, 0x01, 0xCD, 0x15 });   // C200h, BH = 1
            e.Bytes({ 0x9C, 0x58, 0x2E, 0xA2, 0xF4, 0x04 });     // pushf; pop ax; [4F4h] = флаги (CF)
            e.Bytes({ 0x2E, 0xC6, 0x06, 0xF5, 0x04, 0x01 });     // [4F5h] = 1: включено
            e.Byte(0xFB);
            e.Label("wait");
            e.Byte(0xF4);
            e.Byte(0xEB); e.Rel8("wait");
            e.Label("handler");                                  // far: [bp+12] состояние, [bp+10] X, [bp+8] Y
            e.Bytes({ 0x55, 0x89, 0xE5 });
            e.Bytes({ 0x8B, 0x46, 0x0C, 0x2E, 0xA2, 0xF1, 0x04 });
            e.Bytes({ 0x8B, 0x46, 0x0A, 0x2E, 0xA2, 0xF2, 0x04 });
            e.Bytes({ 0x8B, 0x46, 0x08, 0x2E, 0xA2, 0xF3, 0x04 });
            e.Bytes({ 0x2E, 0xC6, 0x06, 0xF0, 0x04, 0x01 });
            e.Bytes({ 0x5D, 0xCB });
            e.Finish();
            LoadReal(*m, e);

            for (int i = 0; i < 100 && m->ram[0x4F5] == 0; i++)
            {
                m->RunSlice(2000);
            }

            // память 9FC00h теперь у DOS: её затирают данные программ
            if (relocated)
            {
                std::memset(m->ram + 0x9FC00, 0x55, 0x400);
            }

            m->MoveMouse(5, 3, 0, 1);

            bool called = RunUntilMark(*m, 1000);

            Check(called && !(m->ram[0x4F4] & 1) && m->ram[0x4F1] == 0x09 && m->ram[0x4F2] == 5 && m->ram[0x4F3] == 3,
                relocated ? "mouse: BIOS mouse works after DOS moves the EBDA (40:0E, Windows 98 Setup)"
                    : "mouse: BIOS INT 15h C2h services and IRQ12 callback (DOS drivers)");
        }

        // мышь PS/2: включить через 8042, получить пакет движения
        {
            auto m = NewMachine();

            X86Emitter e(0x7C00);
            e.Bytes({ 0xB0, 0xD4, 0xE6, 0x64, 0xB0, 0xF4, 0xE6, 0x60 });   // D4, F4: включить передачу
            e.Label("ack");
            e.Bytes({ 0xE4, 0x64, 0xA8, 0x01 });
            e.Byte(0x74); e.Rel8("ack");
            e.Bytes({ 0xE4, 0x60, 0xA2, 0x00, 0x05 });           // [500h] = подтверждение FA
            e.Bytes({ 0xC6, 0x06, 0xF0, 0x04, 0x01 });           // метка: мышь включена
            e.Bytes({ 0xBF, 0x01, 0x05, 0xB9, 0x03, 0x00 });     // три байта пакета -> 501h
            e.Label("next");
            e.Bytes({ 0xE4, 0x64, 0xA8, 0x01 });
            e.Byte(0x74); e.Rel8("next");
            e.Bytes({ 0xE4, 0x60, 0x88, 0x05, 0x47 });           // mov [di], al; inc di
            e.Byte(0xE2); e.Rel8("next");
            e.Byte(0xF4);
            e.Finish();
            LoadReal(*m, e);

            RunSteps(*m, 20000);

            m->ram[Mark] = 0;
            m->MoveMouse(5, 3, 0, 1);

            for (int i = 0; i < 50 && !m->cpu.halted; i++)
            {
                m->RunSlice(2000);
            }

            Check(m->ram[0x500] == 0xFA && m->ram[0x501] == 0x09 && m->ram[0x502] == 5 && m->ram[0x503] == 3,
                "mouse: PS/2 enable and movement packet");
        }
    }


    // ---------------- Dimobox Core, FAT, экраны BIOS ----------------

    // отформатированная дискета FAT12 1.44 МБ
    std::vector<uint8_t> MakeFat12Floppy()
    {
        std::vector<uint8_t> img(1474560, 0);
        uint8_t* bs = img.data();

        bs[0] = 0xEB; bs[1] = 0x3C; bs[2] = 0x90;
        std::memcpy(bs + 3, "DIMOBOX ", 8);
        bs[11] = 0x00; bs[12] = 0x02;       // 512 байт
        bs[13] = 1;                         // секторов в кластере
        bs[14] = 1;                         // зарезервировано
        bs[16] = 2;                         // копий FAT
        bs[17] = 224;                       // записей корня
        bs[19] = 0x40; bs[20] = 0x0B;       // 2880 секторов
        bs[21] = 0xF0;
        bs[22] = 9;                         // секторов на FAT
        bs[24] = 18;
        bs[26] = 2;
        bs[510] = 0x55; bs[511] = 0xAA;

        for (int f = 0; f < 2; f++)
        {
            uint8_t* fat = img.data() + 512 * (1 + f * 9);

            fat[0] = 0xF0; fat[1] = 0xFF; fat[2] = 0xFF;
        }

        return img;
    }


    // жёсткий диск 32 МБ: MBR + раздел FAT16 с сектора 63
    std::vector<uint8_t> MakeFat16Disk()
    {
        const uint32_t total = 65536;
        const uint32_t start = 63;
        const uint32_t sectors = total - start;

        std::vector<uint8_t> img((size_t)total * 512, 0);

        uint8_t* mbr = img.data();
        uint8_t* p = mbr + 446;

        p[0] = 0x80;
        p[4] = 0x06;
        p[8] = (uint8_t)start;
        std::memcpy(p + 12, &sectors, 4);
        mbr[510] = 0x55; mbr[511] = 0xAA;

        uint8_t* bs = img.data() + start * 512;

        bs[0] = 0xEB; bs[1] = 0x3C; bs[2] = 0x90;
        std::memcpy(bs + 3, "DIMOBOX ", 8);
        bs[11] = 0x00; bs[12] = 0x02;
        bs[13] = 4;
        bs[14] = 1;
        bs[16] = 2;
        bs[17] = 0x00; bs[18] = 0x02;       // 512 записей корня
        bs[21] = 0xF8;
        bs[22] = 64;                        // секторов на FAT
        std::memcpy(bs + 32, &sectors, 4);
        bs[510] = 0x55; bs[511] = 0xAA;

        for (int f = 0; f < 2; f++)
        {
            uint8_t* fat = bs + 512 * (1 + f * 64);

            fat[0] = 0xF8; fat[1] = 0xFF; fat[2] = 0xFF; fat[3] = 0xFF;
        }

        return img;
    }


    std::string ScreenText(PcMachine& m)
    {
        std::string s;

        for (int i = 0; i < 80 * 25; i++)
        {
            s += (char)m.ram[0xB8000 + i * 2];
        }

        return s;
    }


    void TestCore()
    {
        std::string floppyPath = TempFile("dimobox_fat12.img");
        std::string hddPath = TempFile("dimobox_fat16.img");

        WriteFile(floppyPath, MakeFat12Floppy());
        WriteFile(hddPath, MakeFat16Disk());

        // тома FAT напрямую
        {
            PcDisk disk;

            disk.Open(floppyPath, true);

            std::vector<std::unique_ptr<PcVolume>> vols = OpenDiskVolumes(disk);

            bool opened = vols.size() == 1 && vols[0]->Describe().find("FAT12") == 0;

            std::vector<uint8_t> text = { 'h', 'e', 'l', 'l', 'o' };
            std::vector<uint8_t> big(3000);

            for (size_t i = 0; i < big.size(); i++)
            {
                big[i] = (uint8_t)(i * 7);
            }

            bool written = opened &&
                vols[0]->WriteFile("\\HELLO.TXT", text) &&
                vols[0]->MakeDirectory("\\GAMES") &&
                vols[0]->WriteFile("\\GAMES\\DATA.BIN", big);

            std::vector<uint8_t> back;
            std::vector<PcFileEntry> list;

            bool read = written && vols[0]->ReadFile("games\\data.bin", back) && back == big &&
                vols[0]->List("\\", list) && list.size() == 2;

            bool removed = read && vols[0]->Remove("\\GAMES\\DATA.BIN") && vols[0]->Remove("\\GAMES") &&
                vols[0]->List("\\", list) && list.size() == 1;

            Check(opened, "fat: FAT12 floppy volume");
            Check(written && read, "fat: write file, make folder, multi-cluster file read back");
            Check(removed, "fat: delete file and empty folder");
        }

        {
            PcDisk disk;

            disk.Open(hddPath, false);

            std::vector<std::unique_ptr<PcVolume>> vols = OpenDiskVolumes(disk);

            Check(vols.size() == 1 && vols[0]->Describe().find("FAT16") == 0, "fat: FAT16 partition found through the MBR");
        }

        // format: пустой диск 64 МБ -> FAT16, динамический VHD 1 ГБ -> FAT32
        {
            const char* names[2] = { "dimobox_format16.img", "dimobox_format32.vhd" };
            const uint32_t sizes[2] = { 64, 1024 };
            const char* kinds[2] = { "FAT16", "FAT32" };

            for (int i = 0; i < 2; i++)
            {
                std::string path = TempFile(names[i]);

                CreateDiskImage(path, sizes[i]);

                bool ok = false;

                {
                    PcDisk disk;
                    std::string text;

                    if (disk.Open(path, false) && FormatHardDisk(disk, text))
                    {
                        std::vector<std::unique_ptr<PcVolume>> vols = OpenDiskVolumes(disk);
                        std::vector<uint8_t> data(10000, 0x5A);
                        std::vector<uint8_t> back;

                        ok = vols.size() == 1 && vols[0]->Describe().find(kinds[i]) == 0 &&
                            vols[0]->MakeDirectory("\\SETUP") &&
                            vols[0]->WriteFile("\\SETUP\\FILE.BIN", data) &&
                            vols[0]->ReadFile("\\SETUP\\FILE.BIN", back) && back == data;
                    }
                }

                Check(ok, std::string("fat: format ") + std::to_string(sizes[i]) + " MB disk as " + kinds[i] + " and use it");

                std::filesystem::remove(path);
            }
        }

        // оболочка: диски, копирование между дисками, пример программы и её запуск
        {
            PcConfig cfg;

            cfg.ramMb = 16;
            cfg.floppy = floppyPath;
            cfg.hdd = hddPath;
            cfg.postDelayMs = 0;

            auto m = std::make_unique<PcMachine>(cfg);

            m->PowerOn();

            m->bios.StartApplet(PcBios::Applet::Shell);

            PcCoreShell& shell = m->bios.Shell();

            bool listed = shell.lastOutput.find("A:") != std::string::npos &&
                shell.lastOutput.find("C:") != std::string::npos &&
                shell.lastOutput.find("FAT16") != std::string::npos;

            shell.Execute("copy A:\\HELLO.TXT C:\\");
            shell.Execute("md C:\\NEW");
            shell.Execute("copy A:\\*.TXT C:\\NEW");

            bool copied = shell.lastOutput.find("1 file(s) copied") != std::string::npos;

            shell.lastOutput.clear();
            shell.Execute("type C:\\NEW\\HELLO.TXT");

            bool typed = shell.lastOutput.find("hello") != std::string::npos;

            shell.Execute("C:");
            shell.Execute("example");
            shell.lastOutput.clear();
            shell.Execute("hello");

            if (m->hv) m->hv->LoadState();      // программа запущена в обход процессора
            auto helloUntil = std::chrono::steady_clock::now() + std::chrono::milliseconds(1000);
            for (int i = 0; (i < 100 || (m->hv && std::chrono::steady_clock::now() < helloUntil)) && shell.ProgramRunning(); i++)
            {
                m->RunSlice(2000);
            }

            bool ran = !shell.ProgramRunning() &&
                shell.lastOutput.find("Hello from a Dimobox Core program!") != std::string::npos &&
                shell.lastOutput.find("Running inside Dimobox Core") != std::string::npos;

            Check(listed, "core: shell lists floppy and hard disk drives");
            Check(copied && typed, "core: copy between drives, wildcards, md, type");
            Check(ran, "core: HELLO.COM written by example runs with INT 21h");

            m.reset();
        }

        // команды DimoboxOS, режимы экрана, графический файловый менеджер
        {
            WriteFile(floppyPath, MakeFat12Floppy());
            WriteFile(hddPath, MakeFat16Disk());

            PcConfig cfg;

            cfg.ramMb = 16;
            cfg.floppy = floppyPath;
            cfg.hdd = hddPath;
            cfg.postDelayMs = 0;

            auto m = std::make_unique<PcMachine>(cfg);

            m->PowerOn();

            m->bios.StartApplet(PcBios::Applet::Shell);

            PcCoreShell& shell = m->bios.Shell();

            shell.Execute("mode 80x50");

            bool mode50 = m->vga.textRows == 50 && m->ram[0x484] == 49;

            shell.Execute("mode 80x25");
            shell.lastOutput.clear();
            shell.Execute("devices");

            bool devices = shell.lastOutput.find("Devices") != std::string::npos &&
                shell.lastOutput.find("IDE hard disk C:") != std::string::npos;

            shell.Execute("write C:\\NOTE.TXT hello from write");
            shell.lastOutput.clear();
            shell.Execute("cat C:\\NOTE.TXT");

            bool written = shell.lastOutput.find("hello from write") != std::string::npos;

            // программа DimoboxOS: исходник -> asm -> run на встроенном движке
            for (const PcCoreShell::DriveView& d : shell.DriveList())
            {
                if (d.letter == 'C')
                {
                    std::string src = "PRINT_STRING \"DIMO OK\"\nHALT\n";

                    d.volume->WriteFile("\\T.ASM", std::vector<uint8_t>(src.begin(), src.end()));
                }
            }

            shell.Execute("asm C:\\T.ASM C:\\T.EXE");
            shell.lastOutput.clear();
            shell.Execute("run C:\\T.EXE");

            bool dexe = shell.lastOutput.find("DIMO OK") != std::string::npos;

            Check(mode50, "core: mode 80x50 text console");
            Check(devices && written, "core: DimoboxOS commands devices, write, cat");
            Check(dexe, "core: asm builds a DimoboxOS program and run executes it (DEXE engine)");

            // графический файловый менеджер
            m->bios.StartApplet(PcBios::Applet::Gui);

            // Тест вызвал BIOS напрямую, в обход ловушки гипервизора.
            // Перед выполнением гостевого цикла передаём ему новые CS:IP и флаги.
            if (m->hv)
            {
                m->hv->LoadState();
            }

            PcCoreGui& gui = m->bios.Gui();

            bool started = m->vga.vbe.enabled && m->vga.vbe.width == 800 && m->vga.vbe.bpp == 32 &&
                gui.PanePath(0) == "C:\\" && gui.PanePath(1) == "A:\\";

            // F7: новая папка
            gui.PressKey(0x4100);

            for (char ch : std::string("NEWDIR"))
            {
                gui.PressKey((uint16_t)(uint8_t)ch);
            }

            gui.PressKey(0x1C0D);

            // NOTE.TXT в панели C: (папки первыми: NEWDIR, затем файлы) -> F5 копирует на A:
            int noteRow = -1;

            std::vector<PcFileEntry> list;

            shell.DriveList()[1].volume->List("\\", list);

            bool folder = false;

            for (const PcFileEntry& e : list)
            {
                folder = folder || (e.directory && e.name == "NEWDIR");
            }

            // встать на NOTE.TXT: Home, затем вниз, пока не дойдём
            gui.PressKey(0x4700);

            std::vector<std::string> order = { "NEWDIR", "NOTE.TXT", "T.ASM", "T.EXE" };

            for (size_t i = 0; i < order.size(); i++)
            {
                if (order[i] == "NOTE.TXT")
                {
                    noteRow = (int)i;
                }
            }

            for (int i = 0; i < noteRow; i++)
            {
                gui.PressKey(0x5000);
            }

            gui.PressKey(0x3F00);   // F5
            gui.PressKey(0x1C0D);   // Yes

            std::vector<uint8_t> copied;

            bool onA = false;

            for (const PcCoreShell::DriveView& d : shell.DriveList())
            {
                if (d.letter == 'A')
                {
                    onA = d.volume->ReadFile("\\NOTE.TXT", copied);
                }
            }

            // мышь: курсор из центра на (+10, -5)
            m->MoveMouse(10, 5, 0, 0);

            auto mouseUntil = std::chrono::steady_clock::now() + std::chrono::milliseconds(m->hv ? 1500 : 0);
            for (int i = 0; i < 30 || std::chrono::steady_clock::now() < mouseUntil; i++)
            {
                m->RunSlice(2000);
            }

            const uint32_t* fb = (const uint32_t*)m->vram.data();

            bool cursor = fb[295 * 800 + 410] == 0x000000 && fb[300 * 800 + 400] != 0x000000;
            if (m->hv && !cursor) std::printf("    hv mouse: %06X %06X exits=%llu %s irq74=%u irq08=%u irq09=%u\n", fb[295 * 800 + 410], fb[300 * 800 + 400],
                (unsigned long long)m->hv->exits, m->hv->failure.c_str(), m->hv->injected[0x74], m->hv->injected[0x08], m->hv->injected[0x09]);

            Check(started, "gui: File Manager opens in VESA 800x600x32 with C: and A: panels");
            Check(folder, "gui: F7 creates a folder");
            Check(onA && copied.size() > 5, "gui: F5 copies the selected file to the other panel's drive");
            Check(cursor, "gui: PS/2 mouse moves the cursor");

            // Блокнот: текст, Ctrl+S, имя файла -> C:\MEMO.TXT
            gui.OpenApp(PcCoreGui::App::Notepad);

            auto typeText = [&](const std::string& s)
            {
                for (char ch : s)
                {
                    gui.PressKey((uint16_t)(uint8_t)ch);
                }
            };

            typeText("HELLO");
            gui.PressKey(0x1C0D);
            typeText("WORLD");
            gui.PressKey(0x1F13);       // Ctrl+S: спросит имя
            typeText("MEMO");
            gui.PressKey(0x1C0D);

            std::vector<uint8_t> memo;

            for (const PcCoreShell::DriveView& d : shell.DriveList())
            {
                if (d.letter == 'C')
                {
                    d.volume->ReadFile("\\MEMO.TXT", memo);
                }
            }

            Check(std::string(memo.begin(), memo.end()) == "HELLO\r\nWORLD", "gui: Notepad edits and saves C:\\MEMO.TXT");

            // консоль в окне
            gui.OpenApp(PcCoreGui::App::Console);
            typeText("ver");
            gui.PressKey(0x1C0D);

            bool ver = false;

            for (const std::string& l : gui.ConsoleText())
            {
                ver = ver || l.find("Dimobox") != std::string::npos;
            }

            Check(ver && m->vga.vbe.enabled, "gui: floating console runs shell commands");

            // сапёр: первый ход открывает область без мин
            gui.OpenApp(PcCoreGui::App::Mines);
            gui.MinesPress(4, 4, false);

            Check(gui.MinesOpened() >= 9, "gui: Minesweeper opens an empty area");

            // музыка через динамик PC
            gui.OpenApp(PcCoreGui::App::Music);
            gui.PlaySong(2);

            // с Intel HD Audio ноты идут в его выход (PCM), без него — на динамик
            bool playing = gui.MelodyPlaying() && ((m->IoRead(0x61, 1) & 3) == 3 || m->hda.QueuedPcm() > 0);

            gui.PressKey(0x011B);       // Esc закрывает окно и выключает звук

            Check(playing && !gui.AppOpen(PcCoreGui::App::Music) && !gui.MelodyPlaying(), "gui: Music plays melodies (HD Audio or PC speaker)");

            // браузер: разбор HTML без сети
            gui.OpenApp(PcCoreGui::App::Browser);
            gui.BrowserShow("<html><head><title>T1</title><style>p{}</style></head><body><h1>Hi</h1><p>A <a href=\"x.html\">link</a> &amp; "
                "<b>bold</b></p><script>bad()</script><ul><li>one</li></ul></body></html>", "http://host/dir/page.html");
            gui.PressKey(0);

            std::string page = gui.BrowserText();

            Check(gui.BrowserTitle() == "T1" && gui.BrowserLinkCount() == 1 && page.find("link") != std::string::npos &&
                page.find("&") != std::string::npos && page.find("bad()") == std::string::npos && page.find("one") != std::string::npos,
                "gui: Browser shows HTML text and links without scripts and styles");

            gui.BrowserShow("<head><title>One &amp; Two</title><base href = 'https://example.test/dir/'></head>"
                "<p>Привет, <b>мир</b>! <a data-href='fake' title='a > b' href = 'manual.html'>guide</a></p>"
                "<p>2 < 3 <img alt='No image &amp; text'></p>", "https://example.test/home?q=a/b");
            gui.PressKey(0);
            const std::string unicodePage = gui.BrowserText();
            Check(gui.BrowserTitle() == "One & Two" && unicodePage.find("Привет, мир!") != std::string::npos &&
                unicodePage.find("2 < 3") != std::string::npos && unicodePage.find("No image & text") != std::string::npos &&
                gui.BrowserLinkUrl(0) == "https://example.test/dir/manual.html",
                "gui: browser preserves Unicode and inline punctuation, reads quoted attributes and resolves base URL");

            // браузер: ссылки с &amp;, <meta refresh>, история и кнопки мышью, колесо, ползунок (сеть подменена)
            {
                PcHttpSetHook([](const std::string& url, PcHttpResult& r)
                    {
                        r.ok = true;
                        r.status = 200;
                        r.contentType = "text/html";
                        r.url = url;

                        if (url.find("/redir") != std::string::npos)
                        {
                            r.body = "<html><head><noscript><META http-equiv='refresh' content=\"0;URL=http://t/target?a=1&amp;b=2\"></noscript></head><body></body></html>";
                            return true;
                        }

                        r.body = "<html><head><title>" + url + "</title></head><body><a href=\"/l/?u=1&amp;v=2\">go</a>";

                        for (int i = 0; i < 200; i++)
                        {
                            r.body += "<p>line</p>";
                        }

                        r.body += "</body></html>";
                        return true;
                    });

                auto settle = [&]()
                {
                    for (int i = 0; i < 400; i++)
                    {
                        gui.Tick();

                        if (!gui.BrowserLoading() && i > 2)
                        {
                            break;
                        }

                        std::this_thread::sleep_for(std::chrono::milliseconds(2));
                    }

                    gui.PressKey(0);
                };

                auto click = [&](int x, int y)
                {
                    gui.MouseAt(x, y, 1);
                    gui.Tick();
                    gui.MouseAt(x, y, 0);
                    gui.Tick();
                    settle();
                };

                gui.OpenApp(PcCoreGui::App::Browser);
                gui.BrowserGo("http://t/p0");
                settle();

                bool amp = gui.BrowserLinkUrl(0) == "http://t/l/?u=1&v=2";

                gui.BrowserGo("http://t/redir");
                settle();

                bool refresh = gui.BrowserAddress() == "http://t/target?a=1&b=2";

                for (int i = 1; i <= 8; i++)
                {
                    gui.BrowserGo("http://t/p" + std::to_string(i));
                    settle();
                }

                int bx, by, hx, hy, sx, sy, sh;
                bool back = true;

                gui.BrowserPoints(bx, by, hx, hy, sx, sy, sh);

                for (int i = 7; i >= 1; i--)
                {
                    click(bx, by);
                    back = back && gui.BrowserAddress() == "http://t/p" + std::to_string(i);
                }

                gui.BrowserPoints(bx, by, hx, hy, sx, sy, sh);
                gui.MouseAt(sx - 100, sy + sh / 2, 0, 3);
                gui.Tick();
                gui.PressKey(0);

                bool wheel = gui.BrowserScroll() == 3 * 54;

                gui.MouseAt(sx, sy + 1, 1);
                gui.Tick();
                gui.PressKey(0);
                gui.MouseAt(sx, sy + sh / 2, 1);
                gui.Tick();
                gui.PressKey(0);

                bool drag = gui.BrowserScroll() > 500;

                gui.MouseAt(sx, sy + sh / 2, 0);
                gui.Tick();
                click(hx, hy);

                bool home = gui.BrowserAddress() == "about:home";

                PcHttpSetHook(nullptr);

                Check(amp && refresh, "gui: Browser decodes &amp; in links and follows <meta refresh>");
                Check(back && home, "gui: Browser buttons work with the mouse after many pages");
                Check(wheel && drag, "gui: Browser scrolls with the mouse wheel and the scrollbar thumb");

                if (!(amp && refresh && back && home && wheel && drag))
                {
                    std::printf("  browser: amp %d refresh %d back %d home %d wheel %d drag %d, addr %s scroll %d\n", amp, refresh, back, home, wheel, drag,
                        gui.BrowserAddress().c_str(), gui.BrowserScroll());
                }
            }

            gui.PressKey(0x011B);

            Check((fb[(600 - 15) * 800 + 2] & 0xFF) < 0x60 && gui.AppOpen(PcCoreGui::App::Notepad), "gui: taskbar and windows on the desktop");

            // калькулятор и свёрнутый файловый менеджер (рабочий стол со значками)
            gui.OpenApp(PcCoreGui::App::Calc);

            for (char ch : std::string("12*34="))
            {
                gui.CalcInput(ch);
            }

            gui.MinimizeFiles();
            gui.PressKey(0);

            Check(gui.CalcText() == "408" && !gui.FilesVisible() && m->vga.vbe.enabled, "gui: Calculator and desktop with icons");

            m.reset();
        }

        std::filesystem::remove(floppyPath);
        std::filesystem::remove(hddPath);

        // нет дисков: экран «No bootable device», F1 открывает Dimobox Core
        {
            auto m = NewMachine();

            bool screen = ScreenText(*m).find("No bootable device.") != std::string::npos &&
                ScreenText(*m).find("F1") != std::string::npos;

            const uint8_t f1[2] = { 0x3B, 0xBB };

            m->PressKeys(f1, 2);

            for (int i = 0; i < 200 && m->bios.CurrentApplet() != PcBios::Applet::Shell; i++)
            {
                if (!m->RunSlice(2000))
                {
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
            }

            Check(screen, "boot: no bootable device screen with F1 / DEL hints");
            Check(m->bios.CurrentApplet() == PcBios::Applet::Shell && ScreenText(*m).find("Dimobox Core") != std::string::npos,
                "boot: F1 opens Dimobox Core");
        }

        // логотип перед загрузкой, затем загрузка с дискеты
        {
            std::string path = TempFile("dimobox_logo_demo.img");

            CreatePcDemoFloppy(path);

            PcConfig cfg;

            cfg.ramMb = 16;
            cfg.floppy = path;
            cfg.postDelayMs = 300;

            auto m = std::make_unique<PcMachine>(cfg);

            m->PowerOn();

            // графическая заставка: VESA 640x480x32, не чёрный кадр
            bool logo = m->vga.vbe.enabled && m->vga.vbe.width == 640 && ((const uint32_t*)m->vram.data())[100 * 640 + 320] != 0 &&
                m->bios.CurrentApplet() == PcBios::Applet::Logo;

            auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(3);

            while (ScreenText(*m).find("16-color test") == std::string::npos && std::chrono::steady_clock::now() < limit)
            {
                if (!m->RunSlice(20000))
                {
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
            }

            Check(logo && ScreenText(*m).find("16-color test") != std::string::npos, "boot: logo for the set time, then boots the OS");

            m.reset();

            std::filesystem::remove(path);
        }
    }


    // быстрый путь 32-битного кода (Fast32): частые инструкции в плоском защищённом режиме
    void TestFast32()
    {
        auto m = NewMachine();

        X86Emitter e(0x7C00);
        e.Byte(0xFA);
        e.Bytes({ 0x0F, 0x01, 0x16 }); e.Abs16("gdtr");                                   // lgdt
        e.Bytes({ 0x0F, 0x20, 0xC0, 0x0C, 0x01, 0x0F, 0x22, 0xC0 });                     // CR0.PE
        e.Bytes({ 0x66, 0xEA }); e.Abs32("pm"); e.Word(0x08);                             // jmp 08:pm (32 бита)

        e.Label("pm");
        e.Bytes({ 0x66, 0xB8, 0x10, 0x00, 0x8E, 0xD8, 0x8E, 0xC0, 0x8E, 0xD0 });          // ds, es, ss = 10h
        e.Byte(0xBC); e.Dword(0x90000);                                                  // mov esp, 90000h
        e.Bytes({ 0x0F, 0xB6, 0x05 }); e.Abs32("byte");                                   // movzx eax, byte [byte]
        e.Bytes({ 0x0F, 0xBE, 0x1D }); e.Abs32("byte");                                   // movsx ebx, byte [byte]
        e.Bytes({ 0xB9, 0x05, 0x00, 0x00, 0x00, 0x31, 0xD2 });                           // ecx = 5, edx = 0
        e.Label("loop");
        e.Bytes({ 0x01, 0xCA });                                                          // add edx, ecx
        e.Byte(0x49);                                                                     // dec ecx
        e.Byte(0x75); e.Rel8("loop");                                                     // jnz loop
        e.Byte(0xE8); e.Rel32("func");                                                    // call func
        e.Bytes({ 0x89, 0x05, 0x00, 0x50, 0x00, 0x00 });                                  // mov [5000h], eax
        e.Bytes({ 0x89, 0x1D, 0x04, 0x50, 0x00, 0x00 });                                  // mov [5004h], ebx
        e.Bytes({ 0x89, 0x15, 0x08, 0x50, 0x00, 0x00 });                                  // mov [5008h], edx
        e.Bytes({ 0x89, 0x35, 0x0C, 0x50, 0x00, 0x00 });                                  // mov [500Ch], esi
        e.Bytes({ 0x83, 0x05, 0x0C, 0x50, 0x00, 0x00, 0x03 });                            // add dword [500Ch], 3
        e.Bytes({ 0xC6, 0x05, 0xF0, 0x04, 0x00, 0x00, 0x01, 0xF4 });                      // метка, hlt
        e.Label("func");
        e.Bytes({ 0x6A, 0x07, 0x5E });                                                    // push 7; pop esi
        e.Bytes({ 0x8D, 0x74, 0x36, 0x01 });                                              // lea esi, [esi+esi+1]
        e.Byte(0xC3);
        e.Label("byte");
        e.Byte(0x9C);

        e.Align(8);
        e.Label("gdt");
        e.Bytes({ 0, 0, 0, 0, 0, 0, 0, 0 });
        e.Bytes({ 0xFF, 0xFF, 0, 0, 0, 0x9A, 0xCF, 0 });
        e.Bytes({ 0xFF, 0xFF, 0, 0, 0, 0x92, 0xCF, 0 });
        e.Label("gdtr");
        e.Word(3 * 8 - 1);
        e.Abs32("gdt");
        e.Finish();

        LoadReal(*m, e);
        RunSteps(*m);

        uint32_t v[4];

        std::memcpy(v, m->ram + 0x5000, 16);

        Check(v[0] == 0x9C && v[1] == 0xFFFFFF9C && v[2] == 15 && v[3] == 18,
            "cpu: 32-bit fast path (MOVZX/MOVSX, ADD/DEC/JNZ, CALL/RET, PUSH/POP, LEA, ALU with memory)");

        if (!(v[0] == 0x9C && v[1] == 0xFFFFFF9C && v[2] == 15 && v[3] == 18))
        {
            std::printf("  fast32: %08X %08X %08X %08X\n", v[0], v[1], v[2], v[3]);
        }
    }


    // снимок состояния: программа считает в памяти и регистре; после восстановления — то же место и значения
    void TestSnapshot()
    {
        {
            std::vector<uint8_t> original(4 * 4096 + 3, 0);
            original[4095] = 0xA5;
            original[2 * 4096 + 1] = 0x33;
            original.back() = 0x7F;
            PcState mem;
            mem.Memory(original.data(), original.size());
            std::vector<uint8_t> restored(original.size(), 0xFF);
            mem.saving = false;
            mem.Memory(restored.data(), restored.size());
            Check(mem.ok && restored == original && mem.Left() == 0,
                "snapshot: sparse RAM restores zero gaps and a partial last page");
            mem.pos = 0;
            mem.data[0] = 6;
            mem.Memory(restored.data(), restored.size());
            Check(!mem.ok && restored == original, "snapshot: reject wrong page count before writing RAM");
            mem.pos = 0;
            mem.ok = true;
            mem.data[0] = 5;
            mem.data.pop_back();
            mem.Memory(restored.data(), restored.size());
            Check(!mem.ok, "snapshot: reject truncated RAM terminator");
        }

        std::string dir = (std::filesystem::temp_directory_path() / "dimobox_snapshot_test").string();
        std::error_code ec;

        std::filesystem::remove_all(dir, ec);

        auto m = NewMachine();

        X86Emitter e(0x7C00);
        e.Label("loop");
        e.Bytes({ 0x66, 0xFF, 0x06, 0x00, 0x50 });       // inc dword [5000h]
        e.Bytes({ 0x66, 0x43 });                         // inc ebx
        e.Byte(0xEB); e.Rel8("loop");
        e.Finish();
        LoadReal(*m, e);

        m->bios.SetApplet(PcBios::Applet::None);
        m->cpu.Run(10000);

        uint32_t counter = 0;
        std::memcpy(&counter, m->ram + 0x5000, 4);

        uint32_t ebx = m->cpu.r[PcCpu::EBX];
        uint32_t eip = m->cpu.eip;

        std::string error;
        m->IoWrite(0x3FB, 0x80, 1);
        m->IoWrite(0x3F8, 12, 1);
        bool saved = m->SaveState(dir, error);
        m->IoWrite(0x3F8, 2, 1);

        m->cpu.Run(5000);

        uint32_t later = 0;
        std::memcpy(&later, m->ram + 0x5000, 4);

        bool loaded = m->LoadState(dir, error);
        Check(loaded && m->IoRead(0x3F8, 1) == 12, "COM1: baud divisor survives snapshot restore");
        m->IoWrite(0x3FB, 3, 1);
        m->IoWrite(0x3F8, 'O', 1);
        m->IoWrite(0x3F8, 'K', 1);
        m->IoWrite(0x3FC, 0x10, 1);
        m->IoWrite(0x3F8, 'X', 1);
        Check(m->SerialLog() == "OK" && m->IoRead(0x3FD, 1) == 0x61 &&
            m->IoRead(0x3F8, 1) == 'X' && m->IoRead(0x3FD, 1) == 0x60,
            "COM1: guest output and UART loopback");

        uint32_t restored = 0;
        std::memcpy(&restored, m->ram + 0x5000, 4);

        Check(saved && loaded && later != counter && restored == counter && m->cpu.r[PcCpu::EBX] == ebx && m->cpu.eip == eip,
            "snapshot: save, run further, restore — memory, registers and EIP come back");

        if (!error.empty())
        {
            std::printf("  snapshot: %s\n", error.c_str());
        }

        std::filesystem::remove_all(dir, ec);
    }


    // JIT: самоизменяющийся код в той же странице — второй вызов функции видит новый непосредственный операнд
    void TestJitSelfModifying()
    {
        auto m = NewMachine();

        X86Emitter e(0x7C00);
        e.Byte(0xFA);
        e.Bytes({ 0x0F, 0x01, 0x16 }); e.Abs16("gdtr");
        e.Bytes({ 0x0F, 0x20, 0xC0, 0x0C, 0x01, 0x0F, 0x22, 0xC0 });
        e.Bytes({ 0x66, 0xEA }); e.Abs32("pm"); e.Word(0x08);
        e.Label("pm");
        e.Bytes({ 0x66, 0xB8, 0x10, 0x00, 0x8E, 0xD8, 0x8E, 0xC0, 0x8E, 0xD0 });
        e.Byte(0xBC); e.Dword(0x90000);
        e.Bytes({ 0x31, 0xF6 });                                                  // xor esi, esi
        e.Label("again");
        e.Byte(0xE8); e.Rel32("func");                                            // call func
        e.Bytes({ 0x89, 0x04, 0xB5, 0x00, 0x50, 0x00, 0x00 });                   // mov [5000h + esi*4], eax
        e.Bytes({ 0xC6, 0x05 }); e.Abs32("imm"); e.Byte(0x07);                    // mov byte [imm], 7
        e.Byte(0x46);                                                             // inc esi
        e.Bytes({ 0x83, 0xFE, 0x02 });                                            // cmp esi, 2
        e.Byte(0x75); e.Rel8("again");                                            // jne again
        e.Bytes({ 0xC6, 0x05, 0xF0, 0x04, 0x00, 0x00, 0x01, 0xF4 });
        e.Label("func");
        e.Byte(0xB8);                                                             // mov eax, imm32
        e.Label("imm");
        e.Dword(3);
        e.Byte(0xC3);
        e.Align(8);
        e.Label("gdt");
        e.Bytes({ 0, 0, 0, 0, 0, 0, 0, 0 });
        e.Bytes({ 0xFF, 0xFF, 0, 0, 0, 0x9A, 0xCF, 0 });
        e.Bytes({ 0xFF, 0xFF, 0, 0, 0, 0x92, 0xCF, 0 });
        e.Label("gdtr");
        e.Word(3 * 8 - 1);
        e.Abs32("gdt");
        e.Finish();

        LoadReal(*m, e);

        for (int i = 0; i < 100 && m->ram[0x4F0] == 0; i++)
        {
            m->cpu.Run(1000);
        }

        uint32_t v[2];

        std::memcpy(v, m->ram + 0x5000, 8);

        Check(m->cpu.jitEnabled && m->ram[0x4F0] == 1 && v[0] == 3 && v[1] == 7,
            "jit: self-modifying code in a translated page is seen on the next call");
    }


    // JIT в реальном режиме: 16-битные адреса [bx+si], [bp+di] (по SS), префиксы 66h, 67h, замена сегмента,
    // смесь переведённых и отданных интерпретатору инструкций — итог совпадает с интерпретатором до байта
    void TestJitReal16()
    {
        X86Emitter e(0x7C00);
        e.Byte(0xFA);
        e.Bytes({ 0xB8, 0x00, 0x20, 0x8E, 0xD8 });                 // ds = 2000h
        e.Bytes({ 0xB8, 0x00, 0x21, 0x8E, 0xE0 });                 // fs = 2100h
        e.Bytes({ 0xB8, 0x00, 0x30, 0x8E, 0xD0, 0xBC, 0x00, 0x02 });       // ss:sp = 3000h:200h
        e.Bytes({ 0x31, 0xC0, 0x8E, 0xC0 });                       // es = 0
        e.Bytes({ 0xC7, 0x06, 0x00, 0x06, 0x96, 0x00 });           // [600h] = 150 проходов
        e.Bytes({ 0xB8, 0x34, 0x12, 0xB9, 0x78, 0x56, 0xBA, 0xBC, 0x9A });
        e.Bytes({ 0xBB, 0x10, 0x00, 0xBE, 0x20, 0x00, 0xBF, 0x30, 0x00, 0xBD, 0x40, 0x00 });
        e.Label("loop");
        e.Bytes({ 0x01, 0x00, 0x11, 0x4B, 0x05, 0x2B, 0x94, 0x00, 0x01, 0x80, 0x35, 0x5A });
        e.Bytes({ 0xFF, 0x87, 0x00, 0x02, 0xF6, 0x58, 0x03, 0xFF, 0x37, 0x8F, 0x85, 0x00, 0x03 });
        e.Bytes({ 0x50, 0x51, 0x58, 0x59, 0x6B, 0xC1, 0x03, 0x8D, 0x80, 0x34, 0x12 });
        e.Bytes({ 0xA3, 0x00, 0x05, 0x8A, 0x0E, 0x01, 0x05, 0x0F, 0xB6, 0x10, 0x0F, 0xBE, 0x05, 0x99, 0x98 });
        e.Bytes({ 0x66, 0x01, 0xC8, 0x66, 0x89, 0x40, 0x08 });
        e.Bytes({ 0x66, 0xBE, 0x10, 0x00, 0x00, 0x00, 0x67, 0x8B, 0x06, 0xBE, 0x20, 0x00 });
        e.Bytes({ 0x84, 0x07, 0x39, 0xC8, 0x76, 0x01, 0x42 });
        e.Byte(0xE8); e.Rel16("sub");
        e.Bytes({ 0x64, 0x89, 0x15, 0xD1, 0xE0, 0x11, 0xD0, 0x19, 0xCA, 0xF7, 0xD1, 0x21, 0xC8, 0x09, 0xD1 });
        e.Bytes({ 0xFE, 0xC4, 0xFE, 0xCE, 0x28, 0xE2, 0x00, 0xF5, 0xA8, 0x0F, 0x3D, 0x00, 0x80, 0x7C, 0x02, 0xF7, 0xD8 });
        e.Bytes({ 0x50, 0x3E, 0xFF, 0x76, 0x02, 0x58, 0x5A });
        e.Bytes({ 0xC1, 0xE8, 0x03, 0xD3, 0xFA, 0xD1, 0xD9, 0xD0, 0xD2, 0xD1, 0xC0 });     // shr sar rcr rcl rol
        e.Bytes({ 0x0F, 0x94, 0x06, 0x10, 0x07, 0x0F, 0x4F, 0xC1 });                       // sete [710h], cmovg ax, cx
        e.Bytes({ 0x87, 0xCA, 0x86, 0x27, 0x92 });                                           // xchg
        e.Bytes({ 0x1E, 0x0F, 0xA1, 0x8C, 0xD2, 0x8C, 0x06, 0x20, 0x07 });                   // push ds, pop fs, mov dx/[720h], ss
        e.Bytes({ 0xF8, 0xF9, 0xF5, 0xFC, 0x13, 0xC1 });                                     // clc stc cmc cld, adc ax, cx
        e.Bytes({ 0xB9, 0x05, 0x00, 0x05, 0x03, 0x00, 0xE2, 0xFB, 0xE3, 0x01, 0x42 });       // loop, jcxz
        e.Bytes({ 0x69, 0xC1, 0x34, 0x12, 0x0F, 0xAF, 0xC2, 0x66, 0x6B, 0xD0, 0x07 });       // imul
        e.Bytes({ 0xB9 }); e.Word(0x0003);
        e.Bytes({ 0x40, 0x39, 0xC2, 0xE1, 0xFB });                                           // loope
        e.Bytes({ 0xFF, 0x0E, 0x00, 0x06 });
        e.Bytes({ 0x0F, 0x85 }); e.Rel16("loop");
        e.Bytes({ 0xBF, 0x00, 0x08, 0xB9, 0x40, 0x00, 0xF3, 0xAA });      // rep stosb в 0:800h
        e.Bytes({ 0x26, 0xC6, 0x06, 0xF0, 0x04, 0x01, 0xFA, 0xF4 });      // метка (es = 0)
        e.Label("sub");
        e.Bytes({ 0x05, 0x07, 0x00, 0xC3 });
        e.Finish();

        uint32_t regs[2][8] = {};
        uint32_t flags[2] = {};
        std::vector<uint8_t> data[2];
        bool marked[2] = {};

        for (int run = 0; run < 2; run++)
        {
            auto m = NewMachine();

            m->cpu.jitEnabled = run == 0;

            for (uint32_t i = 0; i < 0x2400; i++)
            {
                m->ram[0x20000 + i] = (uint8_t)(i * 37 + (i >> 5));
            }

            for (uint32_t i = 0; i < 0x400; i++)
            {
                m->ram[0x30000 + i] = (uint8_t)(i * 11 + 3);
            }

            LoadReal(*m, e);
            marked[run] = RunUntilMark(*m, 3000);

            for (int r = 0; r < 8; r++)
            {
                regs[run][r] = (uint32_t)m->cpu.g[r];
            }

            flags[run] = m->cpu.eflags & 0x8D5;
            data[run].assign(m->ram + 0x20000, m->ram + 0x22400);
            data[run].insert(data[run].end(), m->ram + 0x30000, m->ram + 0x30400);
            data[run].insert(data[run].end(), m->ram + 0x800, m->ram + 0x840);
        }

        Check(marked[0] && marked[1] && std::memcmp(regs[0], regs[1], sizeof(regs[0])) == 0 && flags[0] == flags[1] &&
            data[0] == data[1], "jit: 16-bit real-mode code gives the same registers, flags and memory as the interpreter");
    }


    // bus master DMA (PIIX4): READ DMA сектора 0 в память по таблице PRD, как у драйверов Windows XP и Linux
    void TestIdeDma()
    {
        std::string hddPath = TempFile("dimobox_test_dma.img");

        WriteFile(hddPath, MakeFat16Disk());

        {
            auto m = NewMachine("", hddPath);

            std::memset(m->ram + 0x8000, 0, 512);

            // PRD: 512 байт в 8000h, последняя запись
            const uint32_t prd[2] = { 0x8000, 512 | 0x80000000u };

            std::memcpy(m->ram + 0x6000, prd, 8);

            uint16_t bm = m->bmBase;

            X86Emitter e(0x7C00);
            e.Byte(0xBA); e.Word((uint16_t)(bm + 4));                       // dx = bm + 4
            e.Bytes({ 0x66, 0xB8, 0x00, 0x60, 0x00, 0x00, 0x66, 0xEF });     // out dx, eax = 6000h
            e.Byte(0xBA); e.Word(bm);
            e.Bytes({ 0xB0, 0x08, 0xEE });                                   // направление: в память
            e.Bytes({ 0xBA, 0xF6, 0x01, 0xB0, 0xE0, 0xEE });                 // LBA, ведущий
            e.Bytes({ 0xBA, 0xF2, 0x01, 0xB0, 0x01, 0xEE });                 // 1 сектор
            e.Bytes({ 0x42, 0x30, 0xC0, 0xEE, 0x42, 0xEE, 0x42, 0xEE });     // LBA 0
            e.Bytes({ 0xBA, 0xF7, 0x01, 0xB0, 0xC8, 0xEE });                 // READ DMA
            e.Byte(0xBA); e.Word(bm);
            e.Bytes({ 0xB0, 0x09, 0xEE });                                   // пуск
            e.Byte(0xBA); e.Word((uint16_t)(bm + 2));
            e.Bytes({ 0xEC, 0xA2, 0xF1, 0x04 });                             // [4F1h] = состояние bus master
            e.Bytes({ 0xBA, 0xF7, 0x01, 0xEC, 0xA2, 0xF2, 0x04 });           // [4F2h] = состояние диска
            EmitMark16(e);
            e.Finish();
            LoadReal(*m, e);
            RunUntilMark(*m, 1000);

            Check(bm != 0 && m->ram[0x8000 + 510] == 0x55 && m->ram[0x8000 + 511] == 0xAA && (m->ram[0x4F1] & 0x05) == 0x04 &&
                m->ram[0x4F2] == 0x50, "ide: bus master DMA reads a sector through the PRD table (PIIX4 BAR4)");
        }

        std::remove(hddPath.c_str());
    }


    // пустой жёсткий диск первым в порядке загрузки: его MBR вызывает INT 18h, BIOS переходит к дискете
    // общая папка: папка компьютера -> диск FAT32 с длинными (и русскими) именами -> изменения обратно в папку
    // BIOS Setup: курсора нет, пока мышью не двинули; щелчок по вкладке её открывает
    void TestSetupMouse()
    {
        auto m = NewMachine();

        auto run = [&]() { for (int i = 0; i < 30; i++) m->RunSlice(2000); };
        auto attr = [&](int row, int col) { return m->ram[0xB8000 + (uint32_t)(row * 80 + col) * 2 + 1]; };

        m->bios.StartApplet(PcBios::Applet::Setup);
        run();

        // вторая вкладка: колонка 11 (первая — с колонки 2, ширина 6, зазор 1); центр экрана — клетка (12, 40)
        bool hidden = attr(12, 40) == 0x71 || attr(12, 40) == 0x70;
        uint8_t before = attr(1, 11);

        m->MoveMouse(11 * 8 + 4 - 320, 200 - (1 * 16 + 8), 0, 0);
        run();

        // указатель — пиксельная стрелка XP «Windows Black» поверх кадра: остриё (контур) белое, внутри чёрное; текст не тронут
        bool shown = false;
        {
            std::vector<uint32_t> frame(1024 * 768);
            int w = 0, h = 0, px = 0, py = 0;

            RenderPcScreen(*m, frame.data(), w, h, true);

            int sx = 0, sy = 0;
            bool on = m->bios.SetupPointer(px, py);

            sx = px * w / 640;
            sy = py * h / 400;

            shown = on && px == 11 * 8 + 4 && py == 1 * 16 + 8 && attr(1, 11) == before && w == 640 &&
                (frame[(size_t)sy * w + sx] & 0xFFFFFF) == 0xFFFFFF && (frame[(size_t)(sy + 5) * w + sx + 2] & 0xFFFFFF) == 0;
        }

        m->MoveMouse(0, 0, 0, 1);
        run();
        m->MoveMouse(0, 0, 0, 0);
        run();

        // соседняя клетка той же вкладки: цвет выбранной вкладки; первая вкладка больше не выбрана
        bool opened = attr(1, 12) == 0x71 && attr(1, 3) == 0x1F;

        Check(hidden && shown && opened, "bios setup: mouse cursor appears on movement, click opens a tab");

        if (!(hidden && shown && opened))
        {
            std::printf("  setup mouse: hidden %d shown %d opened %d (attr %02X %02X)\n", hidden, shown, opened, attr(1, 12), attr(1, 3));
        }
    }


    void TestSharedFolder()
    {
        namespace fs = std::filesystem;

        fs::path host = fs::temp_directory_path() / "dimobox_test_shared";
        std::string image = TempFile("dimobox_test_shared.vfat");
        std::error_code ec;

        fs::remove_all(host, ec);
        fs::create_directories(host / "Sub Folder", ec);

        const std::u8string russian8 = u8"Привет мир.txt";
        const std::string russian(reinterpret_cast<const char*>(russian8.data()), russian8.size());

        std::ofstream(host / "Long File Name.txt", std::ios::binary) << "hello";
        std::ofstream(host / "Sub Folder" / "a.bin", std::ios::binary) << "abc";
        std::ofstream(host / fs::path(std::u8string(reinterpret_cast<const char8_t*>(russian.data()), russian.size())),
            std::ios::binary) << "ru";

        std::ofstream(host / "Sub Folder" / "big.bin", std::ios::binary) << std::string(70000, 'x');

        std::vector<uint8_t> guestBig(300001);
        for (size_t i = 0; i < guestBig.size(); i++) guestBig[i] = (uint8_t)(i * 7 + i / 251);

        std::string message;
        PcDisk disk;
        bool built = disk.OpenVirtual(OpenSharedFolder(host.string(), image, message), host.string());

        // гость: читает длинные имена, меняет файл и создаёт новый
        bool seen = false;
        bool synced = false;
        bool reuse = false;

        {
            auto volumes = OpenDiskVolumes(disk);

            if (!volumes.empty())
            {
                std::vector<PcFileEntry> root;
                std::vector<uint8_t> data;

                volumes[0]->List("\\", root);

                bool longName = false;
                bool russianName = false;

                for (const PcFileEntry& e : root)
                {
                    longName = longName || e.name == "Long File Name.txt";
                    russianName = russianName || e.name == russian;
                }

                seen = longName && russianName && volumes[0]->ReadFile("\\Sub Folder\\a.bin", data) && data.size() == 3;

                std::vector<uint8_t> big;
                seen = seen && volumes[0]->ReadFile("\\Sub Folder\\big.bin", big) && big == std::vector<uint8_t>(70000, 'x');

                volumes[0]->WriteFile("\\Long File Name.txt", { 'c', 'h', 'a', 'n', 'g', 'e', 'd' });
                volumes[0]->WriteFile("\\Sub Folder\\New From Guest.txt", { 'n', 'e', 'w' });
                volumes[0]->WriteFile("\\Guest Big.bin", guestBig);
            }

            disk.Flush();
        }

        // обычная проверка переносит файл со второго раза (гость мог ещё писать), выключение — сразу
        SyncSharedDisk(disk, message, false);
        synced = SyncSharedDisk(disk, message, false) && message.find(" 3 files") != std::string::npos;

        // после переноса файл гостя читается уже из папки — содержимое то же
        {
            auto volumes = OpenDiskVolumes(disk);
            std::vector<uint8_t> data;
            synced = synced && !volumes.empty() && volumes[0]->ReadFile("\\Sub Folder\\New From Guest.txt", data) &&
                data == std::vector<uint8_t>{ 'n', 'e', 'w' } && volumes[0]->ReadFile("\\Guest Big.bin", data) && data == guestBig;

            std::ifstream in(host / "Guest Big.bin", std::ios::binary);
            std::vector<uint8_t> onHost((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            synced = synced && onHost == guestBig;
        }

        disk.Close();

        // папка не менялась — тот же диск (описание сохранено при закрытии)
        reuse = disk.OpenVirtual(OpenSharedFolder(host.string(), image, message), host.string()) &&
            message.find("same disk") != std::string::npos;

        {
            auto volumes = OpenDiskVolumes(disk);
            std::vector<uint8_t> data;
            reuse = reuse && !volumes.empty() && volumes[0]->ReadFile("\\Long File Name.txt", data) &&
                data == std::vector<uint8_t>{ 'c', 'h', 'a', 'n', 'g', 'e', 'd' };
        }

        disk.Close();

        std::ifstream changed(host / "Long File Name.txt", std::ios::binary);
        std::string changedText((std::istreambuf_iterator<char>(changed)), std::istreambuf_iterator<char>());

        std::ifstream created(host / "Sub Folder" / "New From Guest.txt", std::ios::binary);
        std::string createdText((std::istreambuf_iterator<char>(created)), std::istreambuf_iterator<char>());

        changed.close();
        created.close();
        fs::remove_all(host, ec);
        fs::remove(image, ec);
        fs::remove(image + ".map", ec);

        if (!(built && seen && synced && reuse))
        {
            fprintf(stderr, "shared: built=%d seen=%d synced=%d reuse=%d (%s)\n", built, seen, synced, reuse, message.c_str());
        }

        Check(built && seen && synced && reuse && changedText == "changed" && createdText == "new",
            "shared folder: virtual FAT32 over a host folder, long names, guest changes copied back, same disk reused");
    }


    // широкие режимы VESA: 1280x720 (16:9) в списке и включается
    void TestVesaWide()
    {
        auto m = NewMachine();

        X86Emitter e(0x7C00);
        e.Bytes({ 0xB8, 0x02, 0x4F, 0xBB, 0x61, 0x41 });             // AX=4F02, BX=4161h (1280x720x32, LFB)
        e.Bytes({ 0xCD, 0x10, 0xA3, 0xF2, 0x04 });                   // INT 10h; [4F2h] = AX
        EmitMark16(e);
        e.Finish();

        LoadReal(*m, e);
        RunUntilMark(*m, 1000);

        uint16_t status = (uint16_t)(m->ram[0x4F2] | (m->ram[0x4F3] << 8));

        Check(status == 0x004F && m->vga.vbe.enabled && m->vga.vbe.width == 1280 && m->vga.vbe.height == 720,
            "vesa: 16:9 mode 1280x720x32 (161h) can be set");
    }


    void TestLargeFramebuffer()
    {
        if (sizeof(void*) < 8) return;
        constexpr uint32_t base = 0xC0000000u, bytes = 512u << 20;
        constexpr uint32_t width = 3392, height = 2400, pitch = width * 4;
        PcConfig cfg;
        cfg.ramMb = 16;
        cfg.vramMb = 512;
        cfg.postDelayMs = 0;
        auto m = std::make_unique<PcMachine>(cfg);
        m->PowerOn();

        // Запись через порты PCI вызывает SyncPci, в отличие от прямой записи конфигурации.
        m->IoWrite(0xCF8, 0x80001010u, 4);
        const uint32_t bar = m->IoRead(0xCFC, 4);
        m->IoWrite(0xCFC, 0xFFFFFFFFu, 4);
        const uint32_t mask = m->IoRead(0xCFC, 4);
        Check(m->lfb == base && m->DirectVram(base) == m->vram.data() &&
            !m->DirectVram(0xFEE00000u) && !m->DirectVram(0xFFFFF000u),
            "video: PCI BAR probe keeps VRAM away from APIC and BIOS");
        m->IoWrite(0xCFC, bar, 4);
        Check(m->vram.size() == bytes && m->pci.vramBytes == bytes && m->lfb == base &&
            bar == (base | 8u) && mask == 0xE0000008u && m->pci.Bar(0x10, 0) == bar,
            "video: 512 MiB BAR0 at C0000000, PCI size probe and restore");
        m->IoWrite(0xCFC, 0xA0000000u, 4);
        Check(m->lfb == 0xA0000000u && m->DirectVram(m->lfb) == m->vram.data() && !m->DirectVram(base),
            "video: valid 512 MiB BAR relocation still moves VRAM");
        m->IoWrite(0xCFC, bar, 4);

        X86Emitter e(0x7C00);
        e.Bytes({ 0xB8, 0x00, 0x4F, 0xBF, 0x00, 0x06, 0xCD, 0x10, 0xA3, 0xF2, 0x04 });
        e.Bytes({ 0xB8, 0x01, 0x4F, 0xB9, 0x78, 0x01, 0xBF, 0x00, 0x08, 0xCD, 0x10, 0xA3, 0xF4, 0x04 });
        e.Bytes({ 0xB8, 0x02, 0x4F, 0xBB, 0x78, 0xC1, 0xCD, 0x10, 0xA3, 0xF6, 0x04 }); // LFB, без очистки
        EmitEnterPm(e);
        e.Bytes({ 0xC7, 0x05 }); e.Dword(base); e.Dword(0x00123456);
        e.Bytes({ 0xC7, 0x05 }); e.Dword(base + pitch * height - 4); e.Dword(0x00ABCDEF);
        e.Bytes({ 0xC7, 0x05 }); e.Dword(base + bytes - 4); e.Dword(0xA5B6C7D8);
        EmitMark32(e);
        EmitGdt(e);
        e.Label("tss"); e.Label("tss2");
        e.Finish();
        LoadReal(*m, e);
        m->SetA20(true);
        const bool ran = RunUntilMark(*m, 3000);
        auto word = [&](uint32_t a) { return m->ram[a] | (uint32_t(m->ram[a + 1]) << 8); };
        const uint32_t list = word(0x610) * 16 + word(0x60E);
        bool listed = false;
        for (uint32_t i = 0; i < 128 && list + i * 2 + 1 < m->ramSize; ++i)
        {
            const uint32_t mode = word(list + i * 2);
            if (mode == 0xFFFF) break;
            if (mode == 0x178) listed = true;
        }
        Check(ran && word(0x4F2) == 0x4F && std::memcmp(m->ram + 0x600, "VESA", 4) == 0 &&
            word(0x612) == bytes / 65536 && listed, "vesa: 512 MiB and mode 178h advertised by INT 10h");
        Check(word(0x4F4) == 0x4F && word(0x810) == pitch && word(0x812) == width && word(0x814) == height &&
            m->ram[0x819] == 32 && (word(0x828) | (word(0x82A) << 16)) == base,
            "vesa: mode 178h reports 3392x2400x32 and matching BAR0");
        std::vector<uint32_t> pixels((size_t)PcMaxFrameWidth * PcMaxFrameHeight);
        int w = 0, h = 0;
        RenderPcScreen(*m, pixels.data(), w, h, false);
        Check(word(0x4F6) == 0x4F && w == (int)width && h == (int)height &&
            pixels[0] == 0xFF123456 && pixels[width * height - 1] == 0xFFABCDEF,
            "vesa: 3392x2400x32 first and last displayed pixels");
        Check(m->vram.size() == bytes && std::memcmp(m->vram.data() + bytes - 4, "\xD8\xC7\xB6\xA5", 4) == 0 &&
            m->DirectVram(base + bytes - 4096) == m->vram.data() + bytes - 4096 && !m->DirectVram(base + bytes),
            "video: 512 MiB aperture ends before E0000000");
    }

    // вторая сетевая карта: слот 9, свой MAC, свои порты; первая не задета
    void TestSecondNic()
    {
        for (const char* model : { "rtl8139", "e1000" })
        {
            PcConfig cfg;

            cfg.ramMb = 16;
            cfg.postDelayMs = 0;
            cfg.nic = "rtl8139";
            cfg.nic2 = model;

            auto m = std::make_unique<PcMachine>(cfg);

            m->PowerOn();

            bool e1k = std::strcmp(model, "e1000") == 0;
            uint32_t id = m->pci.ReadConfig(0, 0x48, 0, 4);
            bool idOk = id == (e1k ? 0x100E8086u : 0x813910ECu);
            bool macOk = true;

            if (!e1k)
            {
                macOk = m->IoRead(m->net2.base + 5, 1) == 0x57 && m->IoRead(m->net.base + 5, 1) == 0x56;
            }
            else
            {
                // IOADDR/IODATA: регистр RAH0..RAL0 (5404h) — старшие байты MAC
                m->IoWrite(m->net2.base, 0x5404, 4);
                macOk = (m->IoRead(m->net2.base + 4, 4) & 0xFFFF) == 0x5734;
            }

            Check(idOk && macOk, std::string("net: second network card (") + model + ") in slot 9 with its own MAC");
        }
    }


    // Realtek RTL8139: MAC из EEPROM 93C46, передача дескриптором, приём в кольцо с CRC32 (её проверяет драйвер
    // Realtek для Windows XP), DHCP-ответ широковещательно на запрос с флагом broadcast
    void TestRtl8139()
    {
        PcConfig cfg;

        cfg.ramMb = 16;
        cfg.postDelayMs = 0;
        cfg.nic = "rtl8139";

        auto m = std::make_unique<PcMachine>(cfg);

        m->PowerOn();

        uint16_t io = m->net.base;

        // EEPROM: чтение слова 7 (MAC 0-1) битами через 9346CR
        auto eeRead = [&](int address)
        {
            uint32_t command = (6u << 6) | (uint32_t)address;   // 1 10 aaaaaa
            uint16_t value = 0;

            m->IoWrite(io + 0x50, 0x88, 1);

            for (int i = 8; i >= 0; i--)
            {
                uint8_t di = (command >> i) & 1 ? 0x02 : 0x00;

                m->IoWrite(io + 0x50, (uint8_t)(0x88 | di), 1);
                m->IoWrite(io + 0x50, (uint8_t)(0x8C | di), 1);
            }

            for (int i = 0; i < 16; i++)
            {
                m->IoWrite(io + 0x50, 0x88, 1);
                m->IoWrite(io + 0x50, 0x8C, 1);
                value = (uint16_t)((value << 1) | (m->IoRead(io + 0x50, 1) & 1));
            }

            m->IoWrite(io + 0x50, 0x00, 1);
            return value;
        };

        uint16_t signature = eeRead(0);
        uint16_t mac01 = eeRead(7);

        // кольцо приёма 8 КБ в 100000h, передача из 200000h
        const uint32_t ring = 0x100000;
        const uint32_t tx = 0x200000;

        m->IoWrite(io + 0x37, 0x10, 1);                     // сброс
        m->IoWrite(io + 0x30, ring, 4);
        m->IoWrite(io + 0x44, 0x0000000E, 4);               // свой MAC, мультикаст, широковещательные
        m->IoWrite(io + 0x3C, 0x0005, 2);                   // ROK, TOK
        m->IoWrite(io + 0x37, 0x0C, 1);                     // приём и передача

        // DHCP DISCOVER с флагом broadcast
        std::vector<uint8_t> f(14 + 20 + 8 + 300, 0);

        std::memset(f.data(), 0xFF, 6);
        f[6] = 0x52; f[7] = 0x54; f[8] = 0x00; f[9] = 0x12; f[10] = 0x34; f[11] = 0x56;
        f[12] = 0x08;
        f[14] = 0x45; f[16] = (uint8_t)((328) >> 8); f[17] = (uint8_t)328; f[22] = 64; f[23] = 17;
        std::memset(f.data() + 30, 0xFF, 4);
        f[35] = 68; f[37] = 67; f[38] = (uint8_t)(308 >> 8); f[39] = (uint8_t)308;

        uint8_t* d = f.data() + 42;

        d[0] = 1; d[1] = 1; d[2] = 6; d[4] = 0x12; d[5] = 0x34; d[10] = 0x80;
        std::memcpy(d + 28, f.data() + 6, 6);
        d[236] = 0x63; d[237] = 0x82; d[238] = 0x53; d[239] = 0x63;
        d[240] = 53; d[241] = 1; d[242] = 1; d[243] = 255;

        std::memcpy(m->ram + tx, f.data(), f.size());
        m->IoWrite(io + 0x20, tx, 4);
        m->IoWrite(io + 0x10, (uint32_t)f.size(), 4);       // OWN = 0: отправить

        bool sent = (m->IoRead(io + 0x10, 4) & 0xA000) == 0xA000;

        for (int i = 0; i < 20 && !(m->IoRead(io + 0x3E, 2) & 1); i++)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            m->net.Update();
        }

        uint16_t isr = (uint16_t)m->IoRead(io + 0x3E, 2);
        uint16_t status = (uint16_t)(m->ram[ring] | (m->ram[ring + 1] << 8));
        uint16_t length = (uint16_t)(m->ram[ring + 2] | (m->ram[ring + 3] << 8));
        const uint8_t* frame = m->ram + ring + 4;

        // CRC32 в конце кадра
        uint32_t crc = 0xFFFFFFFF;

        for (int i = 0; i < length - 4; i++)
        {
            crc ^= frame[i];

            for (int k = 0; k < 8; k++)
            {
                crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1)));
            }
        }

        crc = ~crc;

        uint32_t stored = frame[length - 4] | (frame[length - 3] << 8) | (frame[length - 2] << 16) | ((uint32_t)frame[length - 1] << 24);
        bool broadcastOffer = frame[0] == 0xFF && frame[5] == 0xFF && frame[42 + 242] == 2;

        Check(signature == 0x8129 && mac01 == 0x5452 && sent && (isr & 1) && (status & 1) && length > 300 && crc == stored &&
            broadcastOffer, "net: RTL8139 EEPROM MAC, transmit, receive ring with CRC, DHCP offer broadcast");
    }


    // Intel PRO/1000 (82540EM): PCI 8086:100E, EEPROM через EERD и битами EECD, кольца передачи и приёма, DHCP через NAT
    void TestE1000()
    {
        PcConfig cfg;

        cfg.ramMb = 16;
        cfg.postDelayMs = 0;
        cfg.nic = "e1000";

        auto m = std::make_unique<PcMachine>(cfg);

        m->PowerOn();

        const uint32_t bar = 0xFEBC0000;

        auto rd = [&](uint32_t r) { uint32_t v = 0; m->MmioRead32(bar + r, v); return v; };
        auto wr = [&](uint32_t r, uint32_t v) { m->MmioWrite32(bar + r, v); };

        m->IoWrite(0xCF8, 0x80002000, 4);
        uint32_t id = m->IoRead(0xCFC, 4);

        // EERD: слово 0 = MAC 52:54
        wr(0x14, 0x0001);
        uint32_t eerd = rd(0x14);

        // EECD битами: READ 110b + адрес 1 (MAC 00:12)
        auto ee = [&](uint32_t v) { wr(0x10, v); };
        uint32_t command = (6u << 6) | 1u;

        ee(0x02);

        for (int i = 8; i >= 0; i--)
        {
            uint32_t di = (command >> i) & 1 ? 4 : 0;
            ee(0x02 | di);
            ee(0x03 | di);
            ee(0x02 | di);
        }

        uint16_t word1 = 0;

        // как драйвер Linux: подъём, чтение DO, спад
        for (int i = 0; i < 16; i++)
        {
            ee(0x03);
            word1 = (uint16_t)((word1 << 1) | ((rd(0x10) >> 3) & 1));
            ee(0x02);
        }

        ee(0x00);

        // кольца: передача 300000h, приём 310000h (буферы 320000h)
        const uint32_t txRing = 0x300000, rxRing = 0x310000, rxBuf = 0x320000, txBuf = 0x330000;

        for (int i = 0; i < 8; i++)
        {
            uint64_t a = rxBuf + (uint64_t)i * 2048;
            std::memcpy(m->ram + rxRing + i * 16, &a, 8);
        }

        wr(0x2800, rxRing); wr(0x2804, 0); wr(0x2808, 8 * 16); wr(0x2810, 0); wr(0x2818, 7);
        wr(0x0100, 0x04008002);         // EN, BAM, SECRC
        wr(0x3800, txRing); wr(0x3804, 0); wr(0x3808, 8 * 16); wr(0x3810, 0); wr(0x3818, 0);
        wr(0x0400, 0x0004010A);         // EN, PSP
        wr(0x00D0, 0x9D);               // прерывания приёма и передачи

        // DHCP DISCOVER (как в тесте RTL8139)
        std::vector<uint8_t> f(14 + 20 + 8 + 300, 0);

        std::memset(f.data(), 0xFF, 6);
        f[6] = 0x52; f[7] = 0x54; f[8] = 0x00; f[9] = 0x12; f[10] = 0x34; f[11] = 0x56;
        f[12] = 0x08;
        f[14] = 0x45; f[16] = (uint8_t)((328) >> 8); f[17] = (uint8_t)328; f[22] = 64; f[23] = 17;
        std::memset(f.data() + 30, 0xFF, 4);
        f[35] = 68; f[37] = 67; f[38] = (uint8_t)(308 >> 8); f[39] = (uint8_t)308;

        uint8_t* d = f.data() + 42;

        d[0] = 1; d[1] = 1; d[2] = 6; d[4] = 0x12; d[5] = 0x34; d[10] = 0x80;
        std::memcpy(d + 28, f.data() + 6, 6);
        d[236] = 0x63; d[237] = 0x82; d[238] = 0x53; d[239] = 0x63;
        d[240] = 53; d[241] = 1; d[242] = 1; d[243] = 255;

        std::memcpy(m->ram + txBuf, f.data(), f.size());

        // обычный дескриптор: адрес, длина, EOP | IFCS | RS
        uint64_t a = txBuf;
        uint32_t lower = (uint32_t)f.size() | (0x0B << 24);

        std::memcpy(m->ram + txRing, &a, 8);
        std::memcpy(m->ram + txRing + 8, &lower, 4);
        std::memset(m->ram + txRing + 12, 0, 4);

        wr(0x3818, 1);

        bool sent = rd(0x3810) == 1 && (m->ram[txRing + 12] & 1);

        for (int i = 0; i < 20 && rd(0x2810) == 0; i++)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            m->net.Update();
        }

        uint8_t status = m->ram[rxRing + 12];
        uint16_t length = (uint16_t)(m->ram[rxRing + 8] | (m->ram[rxRing + 9] << 8));
        const uint8_t* frame = m->ram + rxBuf;
        bool offer = frame[0] == 0xFF && frame[12] == 0x08 && length > 300 && frame[42 + 242] == 2;
        uint32_t icr = rd(0x00C0);

        Check(id == 0x100E8086 && (eerd >> 16) == 0x5452 && (eerd & 0x10) && word1 == 0x1200 && sent && (status & 3) == 3 && offer &&
            (icr & 0x80) && (rd(0x0008) & 2), "net: e1000 PCI ID, EEPROM (EERD and bit-banged), transmit ring, receive ring, DHCP offer");
    }


    // Intel HD Audio: PCI 8086:2668, сброс контроллера, команды кодеку через CORB/RIRB и немедленную команду,
    // поток вывода по списку буферов: позиция, прерывание конца буфера (IOC) и звук в микшер хоста
    void TestHda()
    {
        PcConfig cfg;

        cfg.ramMb = 16;
        cfg.postDelayMs = 0;
        cfg.hda = true;

        auto m = std::make_unique<PcMachine>(cfg);

        m->PowerOn();

        uint32_t base = m->HdaBase();
        uint32_t id = m->pci.ReadConfig(0, 0x28, 0x00, 4);
        uint32_t cls = m->pci.ReadConfig(0, 0x28, 0x08, 4) >> 8;

        auto rd = [&](uint32_t o) { uint32_t v = 0; m->MmioRead32(base + o, v); return v; };
        auto wr = [&](uint32_t o, uint32_t v) { m->MmioWrite32(base + o, v); };

        // сброс: CRST 0, затем 1 — кодек 0 в STATESTS
        wr(0x08, 0);
        bool inReset = (rd(0x08) & 1) == 0;
        wr(0x08, 1);
        bool codecPresent = (rd(0x0C) >> 16) & 1;

        // CORB в 100000h, RIRB в 101000h; управляющие байты — побайтовой записью, как пишут драйверы
        wr(0x40, 0x100000);
        wr(0x50, 0x101000);
        m->cpu.PhysWrite8(base + 0x5B, 0x80);       // RIRBWP: сброс
        m->cpu.PhysWrite8(base + 0x5A, 1);          // RINTCNT
        m->cpu.PhysWrite8(base + 0x5C, 0x03);       // RIRB: DMA и прерывание
        m->cpu.PhysWrite8(base + 0x4C, 0x02);       // CORB: DMA

        uint32_t commands[3] = { 0, 0x000F0000, 0x002F0009 };     // корень: ID; узел 2: возможности

        std::memcpy(m->ram + 0x100000, commands, sizeof(commands));
        m->cpu.PhysWrite8(base + 0x48, 2);          // CORBWP

        uint32_t r1 = 0;
        uint32_t r2 = 0;

        std::memcpy(&r1, m->ram + 0x101008, 4);
        std::memcpy(&r2, m->ram + 0x101010, 4);

        bool corb = r1 == PcHda::CodecId && r2 == 0x1D && (rd(0x58) & 0xFF) == 2 && (rd(0x5C) >> 8 & 1);

        // RIRBSTS: запись 1 сбрасывает только свой бит, RIRBCTL рядом не меняется
        m->cpu.PhysWrite8(base + 0x5D, 0x01);
        bool w1c = ((rd(0x5C) >> 8) & 1) == 0 && (rd(0x5C) & 0xFF) == 0x03;

        // немедленная команда: разъём (узел 3) — конфигурация «встроенные динамики»; ЦАП — поток 1
        wr(0x60, 0x003F1C00);
        wr(0x68, 1);
        bool immediate = rd(0x64) == 0x90170110 && (rd(0x68) & 3) == 2;

        wr(0x60, 0x00270610);
        wr(0x68, 3);

        // поток вывода 4 (смещение 100h): 2 буфера по 4800 байт (синус 1 кГц, 48 кГц стерео), IOC на обоих
        for (int i = 0; i < 4800; i++)
        {
            int16_t v = (int16_t)(12000 * std::sin(i * 2 * 3.14159265 * 1000 / 48000));

            std::memcpy(m->ram + 0x110000 + i * 4, &v, 2);
            std::memcpy(m->ram + 0x110000 + i * 4 + 2, &v, 2);
        }

        for (int e = 0; e < 2; e++)
        {
            uint64_t address = 0x110000 + (uint64_t)e * 4800;
            uint32_t length = 4800;
            uint32_t flags = 1;

            std::memcpy(m->ram + 0x102000 + e * 16, &address, 8);
            std::memcpy(m->ram + 0x102000 + e * 16 + 8, &length, 4);
            std::memcpy(m->ram + 0x102000 + e * 16 + 12, &flags, 4);
        }

        m->pic.Write(0x21, 0x00);
        m->pic.Write(0xA1, 0x00);

        wr(0x100, 0x00100000);          // метка потока 1, вне сброса
        wr(0x108, 9600);                // CBL
        wr(0x10C, 0x00000001);          // LVI = 1
        wr(0x110, 0x00110000);          // формат 48 кГц, 16 бит, стерео (старшее слово)
        wr(0x118, 0x102000);            // BDL
        wr(0x20, 0x80000000u | (1u << 4));
        m->cpu.PhysWrite8(base + 0x100, 0x06);      // IOCE + RUN

        bool ioc = false;

        for (int i = 0; i < 60 && !ioc; i++)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            m->hda.Update();
            ioc = (rd(0x100) >> 24) & 0x04;
        }

        bool position = rd(0x104) > 0;
        bool irq = m->IrqPending() && (rd(0x24) & 0x80000010u) == 0x80000010u;

        std::vector<short> out(2048, 0);

        m->hda.Mix(out.data(), (int)out.size(), 44100);

        int peak = 0;

        for (short s : out)
        {
            peak = std::max(peak, std::abs((int)s));
        }

        Check(base == 0xFEB80000 && id == 0x26688086 && cls == 0x040300 && inReset && codecPresent && corb && w1c && immediate &&
            ioc && position && irq && peak > 5000, "hda: ICH6 PCI, reset, CORB/RIRB and immediate codec verbs, output stream IOC and audio");
    }


    // USB 2.0 EHCI: PCI 8086:24CD класс 0C0320, порт с проверочным устройством, сброс порта,
    // асинхронная очередь: GET_DESCRIPTOR через SETUP/IN/OUT, SET_ADDRESS, bulk IN по новому адресу
    void TestUsb()
    {
        PcConfig cfg;

        cfg.ramMb = 16;
        cfg.postDelayMs = 0;
        cfg.usb = true;

        auto m = std::make_unique<PcMachine>(cfg);

        m->PowerOn();

        uint32_t id = m->pci.ReadConfig(0, PcEhci::Devfn, 0x00, 4);
        uint32_t cls = m->pci.ReadConfig(0, PcEhci::Devfn, 0x08, 4) >> 8;
        uint32_t base = m->pci.Bar(PcEhci::Devfn, 0) & ~0xFFFu;

        auto rd = [&](uint32_t o) { uint32_t v = 0; m->MmioRead32(base + o, v); return v; };
        auto wr = [&](uint32_t o, uint32_t v) { m->MmioWrite32(base + o, v); };
        auto put = [&](uint32_t a, uint32_t v) { m->MemWrite(a, &v, 4); };
        auto get = [&](uint32_t a) { uint32_t v = 0; m->MemRead(a, &v, 4); return v; };
        auto run = [&]() { for (int i = 0; i < 20; i++) m->usb.Update(); };

        bool caps = (rd(0x00) & 0xFF) == 0x20 && (rd(0x04) & 0xF) == 4;

        wr(0x60, 1);
        int dev = m->usb.Attach(CreateUsbTestDevice());
        run();

        bool connected = (rd(0x64) & 3) == 3;

        wr(0x64, 0x1000 | 0x100 | 2);
        wr(0x64, 0x1000);
        bool enabled = (rd(0x64) & 5) == 5;

        // QH 10000h (по кругу на себя), qTD 10100h/10120h/10140h, SETUP 11000h, данные 12000h
        const uint32_t qh = 0x10000;
        uint8_t getDesc[8] = { 0x80, 6, 0, 1, 0, 0, 18, 0 };

        m->MemWrite(0x11000, getDesc, 8);
        put(qh + 0x00, qh | 2);
        put(qh + 0x04, 0 | (2u << 12) | (1u << 14) | (1u << 15) | (64u << 16));
        put(qh + 0x08, 0x40000000);
        put(qh + 0x0C, 0);
        put(qh + 0x10, 0x10100);
        put(qh + 0x14, 1);
        put(qh + 0x18, 0);

        auto qtd = [&](uint32_t a, uint32_t next, uint32_t token, uint32_t buffer)
        {
            put(a + 0, next);
            put(a + 4, 1);
            put(a + 8, token);
            put(a + 12, buffer);

            for (int i = 1; i < 5; i++)
            {
                put(a + 12 + i * 4, 0);
            }
        };

        qtd(0x10100, 0x10120, 0x80 | (2u << 8) | (3u << 10) | (8u << 16), 0x11000);
        qtd(0x10120, 0x10140, 0x80 | (1u << 8) | (3u << 10) | (18u << 16) | (1u << 31), 0x12000);
        qtd(0x10140, 1, 0x80 | (0u << 8) | (3u << 10) | (1u << 15) | (1u << 31), 0);

        wr(0x38, qh);
        wr(0x28, 0x3F);
        wr(0x20, 0x00080000 | 0x20 | 1);
        run();

        uint8_t desc[18] = {};

        m->MemRead(0x12000, desc, 18);

        bool descriptor = !(get(0x10140 + 8) & 0x80) && !(get(0x10140 + 8) & 0x40) && desc[0] == 18 && desc[1] == 1 &&
            desc[8] == 0xB0 && desc[9] == 0xD1 && ((get(0x10120 + 8) >> 16) & 0x7FFF) == 0;
        bool interrupt = (rd(0x24) & 1) != 0;

        wr(0x24, 0x3F);

        // SET_ADDRESS 5: SETUP + состояние IN
        uint8_t setAddr[8] = { 0, 5, 5, 0, 0, 0, 0, 0 };

        m->MemWrite(0x11000, setAddr, 8);
        qtd(0x10160, 0x10180, 0x80 | (2u << 8) | (3u << 10) | (8u << 16), 0x11000);
        qtd(0x10180, 1, 0x80 | (1u << 8) | (3u << 10) | (1u << 15) | (1u << 31), 0);
        put(qh + 0x10, 0x10160);
        run();

        bool addressed = !(get(0x10180 + 8) & 0xC0);

        // вторая очередь: адрес 5, конечная точка 1, bulk IN 64 байта в 13000h
        const uint32_t qh2 = 0x10200;

        put(qh + 0x00, qh2 | 2);
        put(qh2 + 0x00, qh | 2);
        put(qh2 + 0x04, 5 | (1u << 8) | (2u << 12) | (512u << 16));
        put(qh2 + 0x08, 0x40000000);
        put(qh2 + 0x0C, 0);
        put(qh2 + 0x10, 0x10300);
        put(qh2 + 0x14, 1);
        put(qh2 + 0x18, 0);
        qtd(0x10300, 1, 0x80 | (1u << 8) | (3u << 10) | (1u << 15) | (64u << 16), 0x13000);
        run();

        char text[8] = {};

        m->MemRead(0x13000, text, 7);

        bool bulk = !(get(0x10300 + 8) & 0xC0) && ((get(0x10300 + 8) >> 16) & 0x7FFF) == 64 - 7 && std::string(text) == "DIMOBOX";

        m->usb.Detach(dev);
        run();

        bool detached = (rd(0x64) & 3) == 2;

        Check(id == 0x24CD8086 && cls == 0x0C0320 && base == PcEhci::DefaultBase && caps && dev > 0 && connected && enabled &&
            descriptor && interrupt && addressed && bulk && detached,
            "usb: EHCI PCI, port reset, GET_DESCRIPTOR via async QH/qTD, SET_ADDRESS, bulk IN, detach");
    }


    // Сенсорный экран и акселерометр (USB HID): дескрипторы, размеры отчётов по описанию HID (сверка с тем,
    // что устройство шлёт), мышь до включения мультитача, касания после Device Mode = 2, данные датчика,
    // подключение и отключение на ходу
    void TestUsbTouch()
    {
        auto s = std::make_shared<UsbInputState>();
        auto dev = CreateUsbTouchDevice(s);
        uint64_t next = 1;

        auto control = [&](std::initializer_list<uint8_t> setup, std::vector<uint8_t> out = {}) -> std::vector<uint8_t>
        {
            std::vector<uint8_t> st(setup);
            size_t length = (size_t)(st[6] | st[7] << 8);

            dev->Submit(next++, 0, 0, st.data(), (st[0] & 0x80) ? std::vector<uint8_t>(length) : out);

            UsbDevice::Done d;

            return dev->Poll(d) && d.result == UsbResult::Ok ? d.data : std::vector<uint8_t>{ 0xEE };
        };

        // размеры отчётов (биты) по описанию HID: [main][id]
        auto sizes = [](const std::vector<uint8_t>& d, std::map<int, int>& in, std::map<int, int>& feature, int& depth)
        {
            int size = 0, count = 0, id = 0;

            depth = 0;

            for (size_t i = 0; i < d.size();)
            {
                uint8_t b = d[i];
                int n = (b & 3) == 3 ? 4 : (b & 3);
                uint32_t v = 0;

                for (int k = 0; k < n && i + 1 + k < d.size(); k++)
                {
                    v |= (uint32_t)d[i + 1 + k] << (8 * k);
                }

                switch (b & 0xFC)
                {
                case 0x74: size = (int)v; break;
                case 0x94: count = (int)v; break;
                case 0x84: id = (int)v; break;
                case 0x80: in[id] += size * count; break;
                case 0xB0: feature[id] += size * count; break;
                case 0xA0: depth++; break;
                case 0xC0: depth--; break;
                }

                i += 1 + n;
            }
        };

        auto devDesc = control({ 0x80, 6, 0, 1, 0, 0, 18, 0 });
        auto cfgDesc = control({ 0x80, 6, 0, 2, 0, 0, 255, 0 });
        auto touchDesc = control({ 0x81, 6, 0, 0x22, 0, 0, 0xFF, 1 });
        auto sensorDesc = control({ 0x81, 6, 0, 0x22, 1, 0, 0xFF, 1 });

        std::map<int, int> tin, tfeat, sin, sfeat;
        int tdepth = 1, sdepth = 1;

        sizes(touchDesc, tin, tfeat, tdepth);
        sizes(sensorDesc, sin, sfeat, sdepth);

        bool descriptors = devDesc.size() == 18 && devDesc[8] == 0xB0 && devDesc[10] == 0x10 && cfgDesc.size() == 59 &&
            cfgDesc[2] == 59 && cfgDesc[4] == 2 && (size_t)(cfgDesc[25] | cfgDesc[26] << 8) == touchDesc.size() &&
            (size_t)(cfgDesc[50] | cfgDesc[51] << 8) == sensorDesc.size() && tdepth == 0 && sdepth == 0 &&
            tin[1] == 6 * 8 && tin[2] == 31 * 8 && tfeat[3] == 8 && tfeat[4] == 16 && sin[1] == 8 * 8 && sfeat[1] == 10 * 8;

        control({ 0, 9, 1, 0, 0, 0, 0, 0 });
        dev->SetConfiguration(1);

        UsbDevice::Done d;

        // мультитач не включён: касание — абсолютная мышь с левой кнопкой
        dev->Submit(next++, 0x81, 3, nullptr, std::vector<uint8_t>(64));
        bool idle = !dev->Poll(d) && s->State() == 2;

        s->Touch(0, 1000, 2000, true);
        bool mouse = dev->Poll(d) && d.data.size() == 7 && d.data[0] == 1 && d.data[1] == 1 &&
            (d.data[2] | d.data[3] << 8) == 1000 && (d.data[4] | d.data[5] << 8) == 2000;

        s->Touch(0, 1000, 2000, false);
        dev->Submit(next++, 0x81, 3, nullptr, std::vector<uint8_t>(64));
        bool release = dev->Poll(d) && d.data.size() == 7 && d.data[1] == 0;

        // Device Mode = 2 (как пишут Windows 7 и Linux): два пальца — один отчёт касаний
        control({ 0x21, 9, 4, 3, 0, 0, 3, 0 }, { 4, 2, 0 });

        auto mode = control({ 0xA1, 1, 4, 3, 0, 0, 3, 0 });
        auto maxc = control({ 0xA1, 1, 3, 3, 0, 0, 2, 0 });

        s->Touch(7, 100, 200, true);
        s->Touch(8, 30000, 31000, true);
        dev->Submit(next++, 0x81, 3, nullptr, std::vector<uint8_t>(64));

        bool touch = s->State() == 1 && mode.size() == 3 && mode[1] == 2 && maxc.size() == 2 && maxc[1] == 5 &&
            dev->Poll(d) && d.data.size() == 32 && d.data[0] == 2 && d.data[31] == 2 && d.data[1] == 3 && d.data[2] == 0 &&
            (d.data[3] | d.data[4] << 8) == 100 && d.data[7] == 3 && d.data[8] == 1 && (d.data[9] | d.data[10] << 8) == 30000;

        // датчик: свойства (интервал 16 мс), затем ускорение
        auto feat = control({ 0xA1, 1, 1, 3, 1, 0, 11, 0 });

        control({ 0x21, 9, 1, 3, 1, 0, 11, 0 }, { 1, 0, 1, 1, 1, 16, 0, 0, 0, 0, 0 });
        s->Accel(0.0f, -0.5f, -0.87f);
        dev->Submit(next++, 0x82, 3, nullptr, std::vector<uint8_t>(64));

        bool sensor = false;

        for (int i = 0; i < 50 && !sensor; i++)
        {
            sensor = dev->Poll(d) && d.data.size() == 9 && d.data[0] == 1 && d.data[1] == 1 &&
                (int16_t)(d.data[5] | d.data[6] << 8) == -50 && (int16_t)(d.data[7] | d.data[8] << 8) == -87;

            if (!sensor)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
        }

        bool features = feat.size() == 11 && feat[2] == 1 && feat[3] == 1 && feat[5] == 100;

        // на ходу: подключить и отключить у машины
        PcConfig cfg;

        cfg.ramMb = 16;
        cfg.postDelayMs = 0;
        cfg.usb = false;
        cfg.touch = true;

        auto m = std::make_unique<PcMachine>(cfg);

        m->PowerOn();

        bool attached = m->usb.enabled && m->usbInput && m->usb.List().size() == 1;
        bool off = m->SetTouch(false) && !m->usbInput && m->usb.List().empty();
        bool on = m->SetTouch(true) && m->usbInput && m->usb.List().size() == 1;

        Check(descriptors && idle && mouse && release && touch && features && sensor && attached && off && on,
            "usb: touch screen + accelerometer HID (descriptors, mouse fallback, multitouch, sensor, hot plug)");
    }


    // Windows 9x: перед загрузкой с диска BIOS дописывает Logo=0 в MSDOS.SYS (с логотипом экран после него чёрный)
    void TestWin9xLogoFix()
    {
        std::string hddPath = TempFile("dimobox_test_win9x.img");

        std::vector<uint8_t> image = MakeFat16Disk();

        image[510] = 0x55;
        image[511] = 0xAA;
        WriteFile(hddPath, image);

        const std::string msdos = "[Paths]\r\nWinDir=C:\\WINDOWS\r\n\r\n[Options]\r\nBootGUI=1\r\n";

        {
            PcDisk disk;

            disk.Open(hddPath, false);

            auto volumes = OpenDiskVolumes(disk);

            if (!volumes.empty())
            {
                volumes[0]->WriteFile("\\MSDOS.SYS", std::vector<uint8_t>(msdos.begin(), msdos.end()));
            }

            disk.Flush();
        }

        std::string patched;

        {
            auto m = NewMachine("", hddPath);

            for (int i = 0; i < 50; i++)
            {
                m->RunSlice(20000);
            }

            auto volumes = OpenDiskVolumes(m->hdd[0]);
            std::vector<uint8_t> data;

            if (!volumes.empty() && volumes[0]->ReadFile("\\MSDOS.SYS", data))
            {
                patched.assign(data.begin(), data.end());
            }
        }

        Check(patched.find("[Options]\r\nLogo=0\r\nBootGUI=1") != std::string::npos,
            "boot: Windows 9x MSDOS.SYS gets Logo=0 (animated logo blacks out the desktop)");
    }


    void TestBootFallthrough()
    {
        std::string hddPath = TempFile("dimobox_test_empty_hdd.img");
        std::string fddPath = TempFile("dimobox_test_boot_fdd.img");

        std::vector<uint8_t> hdd(2048 * 512, 0);

        hdd[0] = 0xCD; hdd[1] = 0x18;
        hdd[510] = 0x55; hdd[511] = 0xAA;

        std::vector<uint8_t> fdd(2880 * 512, 0);
        const uint8_t code[] = { 0xC6, 0x06, 0xF0, 0x04, 0x5A, 0xFA, 0xF4 };     // mov byte [4F0h], 5Ah; cli; hlt

        std::memcpy(fdd.data(), code, sizeof(code));
        fdd[510] = 0x55; fdd[511] = 0xAA;

        WriteFile(hddPath, hdd);
        WriteFile(fddPath, fdd);

        {
            PcConfig cfg;

            cfg.ramMb = 16;
            cfg.floppy = fddPath;
            cfg.hdd = hddPath;
            cfg.bootOrder = "hdd,floppy,cd";
            cfg.postDelayMs = 0;

            auto m = std::make_unique<PcMachine>(cfg);

            m->PowerOn();

            auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(2);

            while (m->ram[0x4F0] != 0x5A && std::chrono::steady_clock::now() < limit)
            {
                if (!m->RunSlice(20000))
                {
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
            }

            Check(m->ram[0x4F0] == 0x5A, "boot: empty hard disk first (MBR calls INT 18h) falls through to the floppy");
        }

        std::remove(hddPath.c_str());
        std::remove(fddPath.c_str());
    }


    // USB-флешка телефона (свой драйвер Bulk-Only + SCSI) на флешке в памяти: чтение, запись, UNIT ATTENTION
    // после подключения, блок 4 КБ (чтение-изменение-запись), только чтение; загрузка BIOS с флешки после
    // пустого жёсткого диска: флешка — 80h, диск C: — 81h (установка Windows с флешки)
    void TestUsbDisk()
    {
        auto media = std::make_shared<std::vector<uint8_t>>(8 * 1024 * 1024);

        for (size_t i = 0; i < media->size(); i++)
        {
            (*media)[i] = (uint8_t)(i * 7 + i / 512);
        }

        std::string error, product;
        auto disk = OpenUsbBotDisk(CreateUsbBotTestTransport(media, 512), true, error, &product);

        bool opened = disk && disk->Size() == media->size() && product == "DIMOBOX Test Flash Disk";

        std::vector<uint8_t> buf(70000 / 512 * 512 + 512 * 64);
        bool read = disk && disk->Read(5 * 512, buf.data(), 512) && std::memcmp(buf.data(), media->data() + 5 * 512, 512) == 0;

        // больше 64 КБ за раз — несколько команд READ(10)
        bool big = disk && disk->Read(100 * 512, buf.data(), (uint32_t)buf.size()) &&
            std::memcmp(buf.data(), media->data() + 100 * 512, buf.size()) == 0;

        std::vector<uint8_t> w(1024, 0xA5);
        bool wrote = disk && disk->Write(7 * 512, w.data(), 1024) && (*media)[7 * 512] == 0xA5 && (*media)[9 * 512 - 1] == 0xA5 &&
            (*media)[9 * 512] == (uint8_t)(9 * 512 * 7 + 9);

        // за концом флешки — ошибка, а не чтение мусора
        bool beyond = disk && !disk->Read(media->size(), buf.data(), 512);

        Check(opened && read && big && wrote && beyond, "usb disk: BOT/SCSI INQUIRY, UNIT ATTENTION, READ CAPACITY, READ(10) >64K, WRITE(10), range error (" + error + ")");

        // флешка с блоком 4 КБ: кусок блока читается и пишется через чтение-изменение-запись
        auto media4 = std::make_shared<std::vector<uint8_t>>(*media);
        auto disk4 = OpenUsbBotDisk(CreateUsbBotTestTransport(media4, 4096), true, error);
        std::vector<uint8_t> part(512, 0x3C);
        bool r4 = disk4 && disk4->Read(1536, buf.data(), 1024) && std::memcmp(buf.data(), media4->data() + 1536, 1024) == 0;
        bool w4 = disk4 && disk4->Write(4096 + 512, part.data(), 512) && (*media4)[4096 + 512] == 0x3C && (*media4)[4096 + 1023] == 0x3C &&
            (*media4)[4096 + 511] == (*media)[4096 + 511] && (*media4)[4096 + 1024] == (*media)[4096 + 1024];

        // только чтение: драйвер запись отвергает, флешка не меняется
        auto ro = OpenUsbBotDisk(CreateUsbBotTestTransport(media, 512), false, error);
        uint8_t before = (*media)[20 * 512];
        bool readOnly = ro && !ro->Write(20 * 512, w.data(), 512) && (*media)[20 * 512] == before;

        Check(r4 && w4 && readOnly, "usb disk: 4K blocks (partial read, read-modify-write), read-only drive refuses writes");

        // загрузка: на пустом диске C: MBR вызывает INT 18h — BIOS переходит к флешке
        std::string hddPath = TempFile("dimobox_test_usbboot_hdd.img");
        std::vector<uint8_t> hdd(2048 * 512, 0);

        hdd[0] = 0xCD; hdd[1] = 0x18;
        hdd[510] = 0x55; hdd[511] = 0xAA;
        WriteFile(hddPath, hdd);

        auto stick = std::make_shared<std::vector<uint8_t>>(4 * 1024 * 1024, 0);
        const uint8_t code[] =
        {
            0x88, 0x16, 0xF0, 0x04,                 // mov [4F0h], dl
            0x31, 0xC0, 0x8E, 0xC0,                 // xor ax,ax; mov es,ax
            0xB8, 0x01, 0x02, 0xB9, 0x01, 0x00,     // mov ax,0201h; mov cx,1
            0xBA, 0x81, 0x00, 0xBB, 0x00, 0x80,     // mov dx,0081h; mov bx,8000h
            0xCD, 0x13,                             // int 13h — сектор 0 диска 81h
            0xC6, 0x06, 0xF1, 0x04, 0x5A,           // mov byte [4F1h], 5Ah
            0xFA, 0xF4                              // cli; hlt
        };

        std::memcpy(stick->data(), code, sizeof(code));
        (*stick)[510] = 0x55; (*stick)[511] = 0xAA;

        {
            PcConfig cfg;

            cfg.ramMb = 16;
            cfg.hdd = hddPath;
            cfg.bootOrder = "hdd,cd,floppy";
            cfg.postDelayMs = 0;

            auto m = std::make_unique<PcMachine>(cfg);

            bool attached = m->AttachUsbDisk(OpenUsbBotDisk(CreateUsbBotTestTransport(stick, 512), false, error), "USB", false);

            m->PowerOn();

            auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(2);

            while (m->ram[0x4F1] != 0x5A && std::chrono::steady_clock::now() < limit)
            {
                if (!m->RunSlice(20000))
                {
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
            }

            // запись гостя на флешку «только чтение» — в памяти
            uint8_t z[512] = { 0x77 };
            bool overlay = m->usbDisk.Write(3, 1, z) && (*stick)[3 * 512] == 0;

            Check(attached && m->ram[0x4F1] == 0x5A && m->ram[0x4F0] == 0x80 && m->ram[0x8000] == 0xCD && m->ram[0x8001] == 0x18 &&
                m->ram[0x475] == 2 && overlay,
                "usb disk: empty C: falls through to the USB flash drive; it boots as 80h, C: becomes 81h; read-only writes stay in memory");
        }

        std::remove(hddPath.c_str());
    }


    void TestBoot()
    {
        std::string path = TempFile("dimobox_test_demo.img");

        bool written = CreatePcDemoFloppy(path);

        Check(written, "demo: floppy image created");

        auto m = NewMachine(path);

        // реальный режим: ждём приглашения нажать клавишу
        auto until = std::chrono::steady_clock::now() + std::chrono::seconds(3);

        auto screenHas = [&](const char* text)
        {
            std::string s;

            for (int i = 0; i < 80 * 25; i++)
            {
                s += (char)m->ram[0xB8000 + i * 2];
            }

            return s.find(text) != std::string::npos;
        };

        auto runUntil = [&](auto condition, int ms)
        {
            auto limit = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);

            while (!condition() && std::chrono::steady_clock::now() < limit)
            {
                if (!m->RunSlice(20000))
                {
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }

                if (m->hv) m->hv->SaveState();      // режим гипервизора: регистры для проверок
            }

            if (!condition()) std::printf("    hv: %s exits=%llu failure=%s\n", m->hyperStatus.c_str(),
                m->hv ? (unsigned long long)m->hv->exits : 0ull, m->hv ? m->hv->failure.c_str() : "-");

            return condition();
        };

        const uint8_t keys[2] = { 0x39, 0xB9 };

        (void)until;

        runUntil([&] { return screenHas("16-color test"); }, 3000);

        Check(screenHas("GenuineIntel") && screenHas("31416"), "demo: boots from floppy, BIOS output and FPU result");

        m->PressKeys(keys, 2);

        bool graphics = runUntil([&] { return m->vga.mode == 0x12 && m->vga.planes[0][79] == 0xFF && m->vga.planes[3][79 + 80 * 479] == 0xFF; }, 3000);

        Check(graphics, "demo: VGA 640x480x16 color bars");

        m->PressKeys(keys, 2);

        runUntil([&] { return screenHas("1024x768 256-color test"); }, 3000);

        m->PressKeys(keys, 2);

        bool vesa = runUntil([&]
            {
                return m->vga.vbe.enabled && m->vga.vbe.width == 1024 &&
                    m->vram[767 * 1024 + 1023] == 255 && m->vram[767 * 1024 + 4] == 1;
            }, 3000);

        int vw = 0;
        int vh = 0;

        std::vector<uint32_t> frame((size_t)PcMaxFrameWidth * PcMaxFrameHeight);

        RenderPcScreen(*m, frame.data(), vw, vh, true);

        Check(vesa && vw == 1024 && vh == 768, "demo: VESA 1024x768x8 through 64 KB banks");

        m->PressKeys(keys, 2);

        runUntil([&] { return screenHas("switch to protected mode"); }, 3000);

        m->PressKeys(keys, 2);

        until = std::chrono::steady_clock::now() + std::chrono::seconds(3);

        while (!screenHas("Timer ticks") && std::chrono::steady_clock::now() < until)
        {
            if (!m->RunSlice(20000))
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        }

        if (m->hv) m->hv->SaveState();

        bool pm = screenHas("Protected mode: ON") && (m->cpu.cr0 & PcCpu::Cr0PG);

        Check(pm, "demo: protected mode with paging");

        // тики идут: подождать ~0.3 с
        until = std::chrono::steady_clock::now() + std::chrono::milliseconds(400);

        while (std::chrono::steady_clock::now() < until)
        {
            if (!m->RunSlice(20000))
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        }

        std::string ticks;

        for (int i = 0; i < 8; i++)
        {
            ticks += (char)m->ram[0xB8000 + 14 * 160 + (26 + i) * 2];
        }

        Check(ticks != "00000000" && ticks.find('0') != std::string::npos, "demo: timer interrupts in protected mode (" + ticks + ")");

        m.reset();

        std::filesystem::remove(path);
    }

}



// снимок файлового менеджера Dimobox Core в BMP (для проверки внешнего вида): --pc-gui-shot <файл>
// BMP 32 бита, строки снизу вверх
static bool SaveBmp(const std::string& path, const uint32_t* pixels, int w, int h)
{
    std::vector<uint8_t> bmp(54 + (size_t)w * h * 4, 0);

    uint32_t fileSize = (uint32_t)bmp.size();
    uint32_t offset = 54;
    uint32_t headerSize = 40;
    int32_t bw = w;
    int32_t bh = h;
    uint16_t planes = 1;
    uint16_t bits = 32;

    bmp[0] = 'B';
    bmp[1] = 'M';
    std::memcpy(&bmp[2], &fileSize, 4);
    std::memcpy(&bmp[10], &offset, 4);
    std::memcpy(&bmp[14], &headerSize, 4);
    std::memcpy(&bmp[18], &bw, 4);
    std::memcpy(&bmp[22], &bh, 4);
    std::memcpy(&bmp[26], &planes, 2);
    std::memcpy(&bmp[28], &bits, 2);

    for (int y = 0; y < h; y++)
    {
        std::memcpy(&bmp[54 + (size_t)(h - 1 - y) * w * 4], &pixels[(size_t)y * w], (size_t)w * 4);
    }

    return WriteFile(path, bmp);
}


// PNG без сжатия (RGB, deflate «stored»): снимок экрана, который откроет любой ИИ-агент и просмотрщик
static bool SavePng(const std::string& path, const uint32_t* pixels, int w, int h)
{
    auto crc = [](const uint8_t* p, size_t n, uint32_t c)
    {
        for (size_t i = 0; i < n; i++)
        {
            c ^= p[i];

            for (int k = 0; k < 8; k++)
            {
                c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1)));
            }
        }

        return c;
    };

    std::vector<uint8_t> raw;
    raw.reserve((size_t)h * (w * 3 + 1));

    for (int y = 0; y < h; y++)
    {
        raw.push_back(0);

        for (int x = 0; x < w; x++)
        {
            uint32_t p = pixels[(size_t)y * w + x];
            raw.push_back((uint8_t)(p >> 16));
            raw.push_back((uint8_t)(p >> 8));
            raw.push_back((uint8_t)p);
        }
    }

    // zlib: заголовок, блоки до 65535 байт без сжатия, Adler-32
    std::vector<uint8_t> z = { 0x78, 0x01 };
    uint32_t a = 1, b = 0;

    for (uint8_t v : raw)
    {
        a = (a + v) % 65521;
        b = (b + a) % 65521;
    }

    for (size_t at = 0; at < raw.size() || at == 0; )
    {
        size_t n = std::min<size_t>(65535, raw.size() - at);
        bool last = at + n >= raw.size();

        z.push_back(last ? 1 : 0);
        z.push_back((uint8_t)n);
        z.push_back((uint8_t)(n >> 8));
        z.push_back((uint8_t)~n);
        z.push_back((uint8_t)(~n >> 8));
        z.insert(z.end(), raw.begin() + at, raw.begin() + at + n);
        at += n;

        if (last)
        {
            break;
        }
    }

    uint32_t adler = (b << 16) | a;

    for (int i = 3; i >= 0; i--)
    {
        z.push_back((uint8_t)(adler >> (i * 8)));
    }

    std::vector<uint8_t> png = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };

    auto chunk = [&](const char* type, const std::vector<uint8_t>& data)
    {
        uint32_t n = (uint32_t)data.size();

        for (int i = 3; i >= 0; i--)
        {
            png.push_back((uint8_t)(n >> (i * 8)));
        }

        size_t start = png.size();
        png.insert(png.end(), type, type + 4);
        png.insert(png.end(), data.begin(), data.end());

        uint32_t c = ~crc(png.data() + start, png.size() - start, 0xFFFFFFFFu);

        for (int i = 3; i >= 0; i--)
        {
            png.push_back((uint8_t)(c >> (i * 8)));
        }
    };

    std::vector<uint8_t> ihdr(13, 0);

    for (int i = 0; i < 4; i++)
    {
        ihdr[i] = (uint8_t)((uint32_t)w >> (24 - i * 8));
        ihdr[4 + i] = (uint8_t)((uint32_t)h >> (24 - i * 8));
    }

    ihdr[8] = 8;    // бит на канал
    ihdr[9] = 2;    // RGB

    chunk("IHDR", ihdr);
    chunk("IDAT", z);
    chunk("IEND", {});

    // через временный файл: читатель не увидит недописанный снимок
    std::string tmp = path + ".tmp";

    if (!WriteFile(tmp, png))
    {
        return false;
    }

    std::error_code ec;
    std::filesystem::rename(tmp, path, ec);
    return !ec;
}


int SavePcGuiShot(const std::string& path, const std::string& scene)
{
    std::string floppyPath = TempFile("dimobox_shot_a.img");
    std::string hddPath = TempFile("dimobox_shot_c.img");

    WriteFile(floppyPath, MakeFat12Floppy());
    WriteFile(hddPath, MakeFat16Disk());

    int result = 1;

    {
        PcConfig cfg;

        cfg.ramMb = 16;
        cfg.floppy = floppyPath;
        cfg.hdd = hddPath;
        cfg.postDelayMs = 0;

        auto m = std::make_unique<PcMachine>(cfg);

        m->PowerOn();
        m->bios.StartApplet(PcBios::Applet::Shell);

        PcCoreShell& shell = m->bios.Shell();

        shell.Execute("md C:\\GAMES");
        shell.Execute("md C:\\DOCS");
        shell.Execute("write C:\\README.TXT Dimobox Core File Manager");
        shell.Execute("C:");
        shell.Execute("example");
        shell.Execute("write A:\\AUTOEXEC.BAT @echo off");

        m->bios.StartApplet(PcBios::Applet::Gui);
        m->bios.Gui().PressKey(0x5000);

        if (scene.rfind("app:", 0) == 0)
        {
            std::ifstream input(std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(scene.data() + 4), scene.size() - 4)), std::ios::binary);
            std::vector<uint8_t> source((std::istreambuf_iterator<char>(input)), {});
            for (auto& drive : shell.DriveList())
            {
                if (drive.letter == 'C') drive.volume->WriteFile("\\DEMO.DAPP", source);
            }
            if (!m->bios.Gui().LaunchApplication('C', "\\DEMO.DAPP")) return 1;
            m->bios.Gui().MinimizeFiles();
            m->bios.Gui().PressKey(0);
        }
        else if (scene == "apps")
        {
            PcCoreGui& g = m->bios.Gui();

            g.OpenApp(PcCoreGui::App::Mines);
            g.MinesPress(4, 4, false);
            g.OpenApp(PcCoreGui::App::Notepad);

            for (char ch : std::string("Hello from Dimobox Notepad!"))
            {
                g.PressKey((uint16_t)(uint8_t)ch);
            }

            g.PressKey(0x011B);
            g.OpenApp(PcCoreGui::App::Console);
            g.ConsoleCommand("ver");
            g.ConsoleCommand("dir");
            g.PressKey(0);
        }
        else if (scene == "desktop")
        {
            PcCoreGui& g = m->bios.Gui();

            g.OpenApp(PcCoreGui::App::Notepad);
            g.PressKey(0x011B);
            g.OpenApp(PcCoreGui::App::System);
            g.OpenApp(PcCoreGui::App::Calc);

            for (char ch : std::string("12*34="))
            {
                g.CalcInput(ch);
            }

            g.MinimizeFiles();
            g.PressKey(0);
        }
        else if (scene == "logo")
        {
            m->config.postDelayMs = 2000;
            m->bios.StartApplet(PcBios::Applet::Logo);
            PcBootLogo::Progress(*m, 0.6);
        }
        else if (scene == "setup")
        {
            m->bios.StartApplet(PcBios::Applet::Setup);
        }

        std::vector<uint32_t> pixels((size_t)PcMaxFrameWidth * PcMaxFrameHeight);
        int w = 0;
        int h = 0;

        RenderPcScreen(*m, pixels.data(), w, h, true);

        result = SaveBmp(path, pixels.data(), w, h) ? 0 : 1;
    }

    std::filesystem::remove(floppyPath);
    std::filesystem::remove(hddPath);

    return result;
}




int RunPcHeadless(const PcConfig& config, const std::string& dir)
{
    std::filesystem::path out(std::u8string(reinterpret_cast<const char8_t*>(dir.data()), dir.size()));
    std::error_code ec;

    std::filesystem::create_directories(out, ec);

#ifdef _WIN32
    InstallCrashReport((out / L"crash.txt").wstring());
#endif

    // журнал можно читать, пока машина работает
    pcTrace = _wfsopen((out / L"trace.txt").c_str(), L"w", _SH_DENYNO);

    auto m = std::make_unique<PcMachine>(config);

    // общая папка (как в ThreadMain): диск D: и перенос записей гостя в папку раз в 3 с
    m->AttachShared();
    auto sharedCheck = std::chrono::steady_clock::now();
    uint32_t sharedWrites = 0;

    m->PowerOn();

    // SMP: потоки процессоров 1.. (как в ThreadMain)
    m->StartAps();

    // файл trace до первого среза: трасса с самой первой инструкции
    if (std::filesystem::exists(out / L"trace", ec))
    {
        int steps = 400;

        {
            std::ifstream traceFile(out / L"trace");
            traceFile >> steps;
        }

        std::filesystem::remove(out / L"trace", ec);
        m->cpu.traceSteps = steps > 0 ? steps : 400;
    }

    // DIMOBOX_AUDIO=1: звук гостя (динамик, SB16, HD Audio, AC'97) — в out\audio.wav (44100 Гц, 16 бит, моно)
    // в реальном времени, как его слышно в окне
    struct HeadlessMix : AudioSource
    {
        AudioSource* sources[3] = {};

        void Mix(short* samples, int count, int rate) override
        {
            for (AudioSource* s : sources)
            {
                if (s) s->Mix(samples, count, rate);
            }
        }
    } audioMix;

    SoundDevice audioDevice;
    std::atomic<bool> audioRunning{ false };
    std::thread audioThread;

    {
        char* flag = nullptr;
        size_t flagLength = 0;

        if (_dupenv_s(&flag, &flagLength, "DIMOBOX_AUDIO") == 0 && flag)
        {
            std::free(flag);

            audioMix.sources[0] = config.sound ? &m->sb16 : nullptr;
            audioMix.sources[1] = config.hda ? &m->hda : nullptr;
            audioMix.sources[2] = config.ac97 ? &m->ac97 : nullptr;
            audioDevice.source = &audioMix;
            m->speaker = &audioDevice;
            audioRunning = true;

            audioThread = std::thread([&, path = out / L"audio.wav"]()
                {
                    FILE* f = nullptr;

                    if (_wfopen_s(&f, path.c_str(), L"wb") != 0 || !f)
                    {
                        return;
                    }

                    uint8_t header[44] = {};
                    std::fwrite(header, 1, 44, f);

                    uint32_t total = 0;
                    std::vector<short> buffer;
                    auto start = std::chrono::steady_clock::now();
                    uint64_t written = 0;

                    while (audioRunning)
                    {
                        std::this_thread::sleep_for(std::chrono::milliseconds(10));

                        uint64_t due = (uint64_t)(std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count() * SoundDevice::SampleRate);

                        if (due > written)
                        {
                            buffer.assign((size_t)(due - written), 0);
                            audioDevice.Fill(buffer.data(), (int)buffer.size());
                            std::fwrite(buffer.data(), 2, buffer.size(), f);
                            total += (uint32_t)buffer.size() * 2;
                            written = due;
                        }
                    }

                    auto put32 = [&](int at, uint32_t v) { std::memcpy(header + at, &v, 4); };
                    auto put16 = [&](int at, uint16_t v) { std::memcpy(header + at, &v, 2); };

                    std::memcpy(header, "RIFF", 4); put32(4, 36 + total); std::memcpy(header + 8, "WAVEfmt ", 8);
                    put32(16, 16); put16(20, 1); put16(22, 1); put32(24, SoundDevice::SampleRate); put32(28, SoundDevice::SampleRate * 2);
                    put16(32, 2); put16(34, 16); std::memcpy(header + 36, "data", 4); put32(40, total);
                    std::fseek(f, 0, SEEK_SET);
                    std::fwrite(header, 1, 44, f);
                    std::fclose(f);
                });
        }
    }

    // DIMOBOX_WATCH=<hex>: записи в этот физический адрес попадают в журнал с адресом инструкции
    char* watch = nullptr;
    size_t watchLength = 0;

    if (_dupenv_s(&watch, &watchLength, "DIMOBOX_WATCH") == 0 && watch)
    {
        m->cpu.watchPhys = (uint32_t)std::strtoul(watch, nullptr, 16);
        std::free(watch);
    }

    std::vector<uint32_t> pixels((size_t)PcMaxFrameWidth * PcMaxFrameHeight);
    auto next = std::chrono::steady_clock::now();
    int shot = 0;
    uint64_t lastInstructions = 0;
    int idleSlices = 0;
    int slices = 0;
    std::map<uint16_t, int> csSamples;
    std::map<uint16_t, int> allSamples;

    // раз в 2 секунды: screen.bmp и state.txt; keys.txt — нажатия (k <скан-коды hex>) и мышь (m dx dy кнопки);
    // файл profile — профилировщик считает выборки (с --profile), файл stop или выключение гостем (ACPI S5) — завершить
    while (!std::filesystem::exists(out / L"stop", ec) && !m->powerOffRequested)
    {
        // перезагрузка из гостя (8042, CF9h, тройная ошибка) — как в окне
        if (m->resetRequested)
        {
            // экран перед перезагрузкой (синий экран и т. п.) — reset<N>.bmp
            {
                static int resets = 0;
                int w = 0;
                int h = 0;

                RenderPcScreen(*m, pixels.data(), w, h, true);
                SaveBmp((out / (L"reset" + std::to_wstring(++resets) + L".bmp")).string(), pixels.data(), w, h);

                if (pcTrace)
                {
                    std::fprintf(pcTrace, "reset %d at %04X:%08X\n", resets, m->cpu.seg[PcCpu::CS].sel, m->cpu.eip);
                    m->cpu.DumpHistory("reset");

                    // x86-64: стек (64 КБ) в reset<N>_stack.bin и коды bugcheck на нём (KeBugCheckEx: адрес возврата,
                    // код, 4 параметра)
                    if (m->cpu.LongMode())
                    {
                        PcCpu& c64 = m->cpu;
                        std::vector<uint8_t> st(0x10000);
                        uint32_t savedCr2 = c64.cr2;
                        uint32_t savedHigh = c64.cr2High;

                        for (uint32_t i = 0; i < st.size(); i++)
                        {
                            try
                            {
                                uint8_t perm = 0;
                                uint64_t phys = c64.Walk4(c64.g[4] + i, false, false, perm);

                                st[i] = phys < m->ramSize ? m->ram[phys] : 0;
                            }
                            catch (...)
                            {
                            }
                        }

                        c64.cr2 = savedCr2;
                        c64.cr2High = savedHigh;

                        std::ofstream(out / (L"reset" + std::to_wstring(resets) + L"_stack.bin"), std::ios::binary)
                            .write((const char*)st.data(), (std::streamsize)st.size());

                        // точный код: образ ядра ниже RIP (MZ/PE), экспорт KiBugCheckData — код и 4 параметра
                        {
                            auto rd = [&](uint64_t lin, void* data, size_t n) -> bool
                            {
                                for (size_t i = 0; i < n; i++)
                                {
                                    try
                                    {
                                        uint8_t perm = 0;
                                        uint64_t phys = c64.Walk4(lin + i, false, false, perm);

                                        if (phys >= m->ramSize)
                                        {
                                            return false;
                                        }

                                        ((uint8_t*)data)[i] = m->ram[phys];
                                    }
                                    catch (...)
                                    {
                                        return false;
                                    }
                                }

                                return true;
                            };

                            uint64_t image = c64.Rip() & ~0xFFFull;
                            bool found = false;

                            for (int pages = 0; pages < 0x4000 && !found; pages++, image -= 0x1000)
                            {
                                uint16_t mz = 0;
                                uint32_t pe = 0;
                                uint32_t sig = 0;

                                if (!rd(image, &mz, 2) || mz != 0x5A4D || !rd(image + 0x3C, &pe, 4) || pe > 0x1000 ||
                                    !rd(image + pe, &sig, 4) || sig != 0x00004550)
                                {
                                    continue;
                                }

                                uint32_t dir[2] = {};

                                if (!rd(image + pe + 0x88, dir, 8) || !dir[0])
                                {
                                    continue;
                                }

                                uint32_t ex[10] = {};

                                rd(image + dir[0], ex, sizeof(ex));

                                for (uint32_t k = 0; k < ex[6] && k < 8000; k++)
                                {
                                    uint32_t nameRva = 0;
                                    char name[32] = {};

                                    rd(image + ex[8] + k * 4, &nameRva, 4);
                                    rd(image + nameRva, name, 15);

                                    if (std::strcmp(name, "KiBugCheckData") == 0)
                                    {
                                        uint16_t ordinal = 0;
                                        uint32_t rva = 0;
                                        uint64_t data[5] = {};

                                        rd(image + ex[9] + k * 2, &ordinal, 2);
                                        rd(image + ex[7] + ordinal * 4, &rva, 4);
                                        rd(image + rva, data, sizeof(data));

                                        std::fprintf(pcTrace, "KiBugCheckData (ядро %016llX): %llX (%llX, %llX, %llX, %llX)\n",
                                            (unsigned long long)image, (unsigned long long)data[0], (unsigned long long)data[1],
                                            (unsigned long long)data[2], (unsigned long long)data[3], (unsigned long long)data[4]);
                                        // исключение в ядре (1E/7E/8E/3B): код вокруг адреса сбоя — в reset<N>_code.bin
                                        uint64_t at = (data[0] == 0x0A || data[0] == 0xD1) ? data[4] : data[2];
                                        std::vector<uint8_t> code(0x180);

                                        if (rd(at - 0x100, code.data(), code.size()))
                                        {
                                            std::ofstream(out / (L"reset" + std::to_wstring(resets) + L"_code.bin"), std::ios::binary)
                                                .write((const char*)code.data(), (std::streamsize)code.size());
                                        }

                                        std::fprintf(pcTrace, "regs at reset: rsp %016llX\n", (unsigned long long)c64.g[4]);
                                        found = true;
                                        break;
                                    }
                                }
                            }
                        }

                        for (size_t o = 8; o + 40 <= st.size(); o += 8)
                        {
                            uint64_t ret = 0;
                            uint64_t code = 0;

                            std::memcpy(&ret, st.data() + o - 8, 8);
                            std::memcpy(&code, st.data() + o, 8);

                            if (code > 0 && code < 0x200 && (ret >> 40) == 0xFFFFF8)
                            {
                                uint64_t p[4];

                                std::memcpy(p, st.data() + o + 8, 32);
                                std::fprintf(pcTrace, "bugcheck64 at rsp+%zX: ret %016llX code %llX (%llX, %llX, %llX, %llX)\n", o,
                                    (unsigned long long)ret, (unsigned long long)code, (unsigned long long)p[0],
                                    (unsigned long long)p[1], (unsigned long long)p[2], (unsigned long long)p[3]);
                            }
                        }
                    }

                    // параметры синего экрана: код ошибки и 4 параметра остаются в кадре KeBugCheckEx выше по стеку
                    PcCpu& c = m->cpu;
                    auto dword = [&](uint32_t a)
                    {
                        int b0 = c.DebugByte(a);
                        int b1 = c.DebugByte(a + 1);
                        int b2 = c.DebugByte(a + 2);
                        int b3 = c.DebugByte(a + 3);

                        return b0 < 0 || b1 < 0 || b2 < 0 || b3 < 0 ? 0xEEEEEEEEu : (uint32_t)(b0 | b1 << 8 | b2 << 16 | b3 << 24);
                    };

                    static const uint32_t codes[] = { 0x0A, 0x1E, 0x3B, 0x50, 0x5C, 0x5D, 0x78, 0x7B, 0x7E, 0x7F, 0x9C, 0xA5, 0xD1,
                        0x101, 0x124 };

                    // код вокруг адреса: mem_<начало>.bin (512 КБ) для дизассемблера
                    auto dumpAround = [&](uint32_t p)
                    {
                        uint32_t from = (p & ~0xFFFu) - 0x40000;

                        if (p < 0x80000000u || p == 0xEEEEEEEEu || std::filesystem::exists(out / (L"mem_" + std::to_wstring(from) + L".bin"), ec))
                        {
                            return;
                        }

                        std::vector<uint8_t> bytes(0x80000);

                        for (uint32_t b = 0; b < bytes.size(); b++)
                        {
                            int x = c.DebugByte(from + b);

                            bytes[b] = (uint8_t)(x < 0 ? 0 : x);
                        }

                        std::ofstream(out / (L"mem_" + std::to_wstring(from) + L".bin"), std::ios::binary)
                            .write((const char*)bytes.data(), (std::streamsize)bytes.size());
                    };

                    uint32_t sp = c.seg[PcCpu::SS].base + c.r[PcCpu::ESP];

                    for (uint32_t i = 0; i < 8192; i++)
                    {
                        uint32_t v = dword(sp + i * 4);

                        for (uint32_t code : codes)
                        {
                            if (v == code)
                            {
                                std::fprintf(pcTrace, "bugcheck candidate at esp+%X: %X (%08X, %08X, %08X, %08X)\n", i * 4, v,
                                    dword(sp + i * 4 + 4), dword(sp + i * 4 + 8), dword(sp + i * 4 + 12), dword(sp + i * 4 + 16));

                                // 0x7E: параметр 4 — CONTEXT (x86): Ebp B4h, Eip B8h, Esp C4h; цепочка вызовов по EBP
                                if (code == 0x7E && i < 0x200)
                                {
                                    uint32_t ctx = dword(sp + i * 4 + 16);
                                    uint32_t ebp = dword(ctx + 0xB4);
                                    uint32_t esp = dword(ctx + 0xC4);

                                    std::fprintf(pcTrace, "  context eip %08X esp %08X ebp %08X eax %08X ecx %08X edx %08X\n  stack:",
                                        dword(ctx + 0xB8), esp, ebp, dword(ctx + 0xB0), dword(ctx + 0xAC), dword(ctx + 0xA8));

                                    for (uint32_t s = 0; s < 24; s++)
                                    {
                                        std::fprintf(pcTrace, " %08X", dword(esp + s * 4));
                                    }

                                    dumpAround(dword(esp + 12));

                                    std::fprintf(pcTrace, "\n  callers:");

                                    for (int f = 0; f < 12 && ebp > 0x80000000u && ebp != 0xEEEEEEEEu; f++)
                                    {
                                        std::fprintf(pcTrace, " %08X", dword(ebp + 4));
                                        dumpAround(dword(ebp + 4));
                                        ebp = dword(ebp);
                                    }

                                    std::fprintf(pcTrace, "\n");
                                }

                                for (int k = 1; k <= 4; k++)
                                {
                                    dumpAround(dword(sp + i * 4 + k * 4));
                                }
                            }
                        }
                    }

                    std::fflush(pcTrace);
                }
            }

            m->HoldAps();
            m->FlushDisks();
            m->PowerOn();
            m->ReleaseAps();
        }

        slices++;

        // где процессор: сегмент кода перед каждой порцией (гистограмма в state.txt)
        csSamples[m->cpu.seg[PcCpu::CS].sel]++;
        allSamples[(uint16_t)(m->cpu.seg[PcCpu::CS].sel | (!m->cpu.V86() && m->cpu.seg[PcCpu::CS].big ? 0x8000 : 0))]++;

        uint32_t bspSeen = m->apWake[0].load();

        if (m->sharedReady && std::chrono::steady_clock::now() - sharedCheck > std::chrono::seconds(3) &&
            (m->hdd[1].writes != sharedWrites || SharedSyncPending(m->hdd[1])))
        {
            std::string message;
            sharedCheck = std::chrono::steady_clock::now();
            sharedWrites = m->hdd[1].writes;
            SyncSharedDisk(m->hdd[1], message, false);
            fprintf(stderr, "%s\n", message.c_str());
        }

        if (!m->RunSlice(200000))
        {
            idleSlices++;

            if (m->cpuCount > 1)
            {
                // несколько процессоров: IPI будит сразу (как в ThreadMain)
                std::unique_lock<std::mutex> lock(m->bspMutex);
                m->bspCv.wait_for(lock, std::chrono::milliseconds(1), [&] { return m->apWake[0].load() != bspSeen; });
            }
            else
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        }

        if (std::chrono::steady_clock::now() < next)
        {
            continue;
        }

        next += std::chrono::seconds(2);

        profileGate = std::filesystem::exists(out / L"profile", ec);

        // файл memdump «<адрес hex> <байт hex>»: физическая память -> mem.bin (разбор горячего кода)
        if (std::filesystem::exists(out / L"memdump", ec))
        {
            std::ifstream req(out / L"memdump");
            std::string a, n;
            req >> a >> n;
            req.close();
            std::filesystem::remove(out / L"memdump", ec);
            uint32_t at = (uint32_t)std::strtoul(a.c_str(), nullptr, 16);
            uint32_t len = (uint32_t)std::strtoul(n.c_str(), nullptr, 16);

            if ((uint64_t)at + len <= m->ramSize)
            {
                std::ofstream bin(out / L"mem.bin", std::ios::binary);
                bin.write((const char*)m->ram + at, len);
            }
        }

        // файл bug: как при перезагрузке — ищем код синего экрана на стеке, сохраняем код вокруг (для зависаний на jmp $)
        if (std::filesystem::exists(out / L"bug", ec))
        {
            std::filesystem::remove(out / L"bug", ec);
            m->resetRequested = true;
        }

        // файл keys: набрать текст (раскладка US); {win+r} — Win+R, {enter} — Enter
        if (std::filesystem::exists(out / L"keys", ec))
        {
            std::ifstream keysFile(out / L"keys");
            std::string text((std::istreambuf_iterator<char>(keysFile)), std::istreambuf_iterator<char>());
            keysFile.close();
            std::filesystem::remove(out / L"keys", ec);

            static const char* rows[] = { "1234567890-=", "qwertyuiop[]", "asdfghjkl;'", "zxcvbnm,./" };
            static const uint8_t starts[] = { 0x02, 0x10, 0x1E, 0x2C };
            static const char* shifted = "!@#$%^&*()_+QWERTYUIOP{}ASDFGHJKL:\"ZXCVBNM<>?";
            static const char* plain = "1234567890-=qwertyuiop[]asdfghjkl;'zxcvbnm,./";
            std::vector<uint8_t> codes;

            auto tap = [&](uint8_t sc, bool shift)
            {
                if (shift) codes.push_back(0x2A);
                codes.push_back(sc);
                codes.push_back((uint8_t)(sc | 0x80));
                if (shift) codes.push_back(0xAA);
            };

            for (size_t k = 0; k < text.size(); k++)
            {
                if (text.compare(k, 7, "{win+r}") == 0)
                {
                    codes.insert(codes.end(), { 0xE0, 0x5B, 0x13, 0x93, 0xE0, 0xDB });
                    k += 6;
                    continue;
                }

                if (text.compare(k, 7, "{enter}") == 0)
                {
                    tap(0x1C, false);
                    k += 6;
                    continue;
                }

                char ch = text[k];
                bool shift = false;

                if (ch == ' ') { tap(0x39, false); continue; }
                if (ch == '\\') { tap(0x2B, false); continue; }
                if (ch == '\n' || ch == '\r') continue;

                if (const char* s = std::strchr(shifted, ch))
                {
                    ch = plain[s - shifted];
                    shift = true;
                }

                for (int row = 0; row < 4; row++)
                {
                    if (const char* p = std::strchr(rows[row], ch))
                    {
                        tap((uint8_t)(starts[row] + (p - rows[row])), shift);
                        break;
                    }
                }
            }

            // по частям: буфер контроллера клавиатуры небольшой
            for (size_t k = 0; k < codes.size(); k += 8)
            {
                m->PressKeys(codes.data() + k, (int)std::min<size_t>(8, codes.size() - k));
                m->RunSlice(3000000);
            }
        }

        // файл trace: записать в журнал следующие 400 инструкций (или сколько написано в файле)
        if (std::filesystem::exists(out / L"trace", ec))
        {
            int steps = 400;

            {
                std::ifstream traceFile(out / L"trace");
                traceFile >> steps;
            }

            std::filesystem::remove(out / L"trace", ec);
            m->cpu.traceSteps = steps > 0 ? steps : 400;
        }

        double mips = (double)(m->cpu.instructions - lastInstructions) / 2e6;

        lastInstructions = m->cpu.instructions;

        int w = 0;
        int h = 0;

        RenderPcScreen(*m, pixels.data(), w, h, true);
        SaveBmp((out / L"screen.bmp").string(), pixels.data(), w, h);
        SavePng((out / L"screen.png").string(), pixels.data(), w, h);

        PcVga& v = m->vga;
        PcCpu& c = m->cpu;
        const uint8_t* ebda = m->bios.Ebda();

        FILE* f = nullptr;

        if (_wfopen_s(&f, (out / L"state.txt").c_str(), L"w") == 0 && f)
        {
            if (m->hv) m->hv->SaveState();

            static uint64_t lastInstr = 0, lastJit = 0;
            double jitShare = c.instructions > lastInstr ? 100.0 * (double)(c.jitInstructions - lastJit) / (double)(c.instructions - lastInstr) : 0;
            lastInstr = c.instructions;
            lastJit = c.jitInstructions;

            std::fprintf(f, "shot %d mode %02X misc %02X cs:eip %04X:%08X cr0 %08X  %.1f MIPS (jit %.0f%%), idle slices %d/%d  hv: %s exits %llu\nattr:", ++shot,
                (int)v.mode, v.misc, c.seg[PcCpu::CS].sel, c.eip, c.cr0, mips, jitShare, idleSlices, slices, m->hyperStatus.c_str(),
                m->hv ? (unsigned long long)m->hv->exits : 0ull);
            std::fprintf(f, "voodoo tris %llu pixels %llu swaps %llu\n", (unsigned long long)m->voodoo.triangles, (unsigned long long)m->voodoo.pixelsOut.load(), (unsigned long long)m->voodoo.swaps);
            if (m->dgpu.enabled) std::fprintf(f, "%s\n", m->dgpu.Status().c_str());
            const auto serial = m->SerialLog();
            if (!serial.empty()) std::fprintf(f, "COM1:\n%s\n", serial.c_str());
            std::fprintf(f, "vbe %d mode %X %dx%dx%d pitch %u start %X lfb %X\n", (int)v.vbe.enabled, v.vbe.mode, v.vbe.width, v.vbe.height, v.vbe.bpp, v.vbe.pitch, v.vbe.start, m->lfb);
            const auto& boot = m->bootHleStats;
            std::fprintf(f, "bootHle=%d instructions=%llu copy=%llu fill=%llu scan=%llu pio=%llu\n",
                int(m->BootHleActive()), (unsigned long long)c.instructions, (unsigned long long)boot.copyBytes,
                (unsigned long long)boot.fillBytes, (unsigned long long)boot.scanBytes, (unsigned long long)boot.pioBytes);

            // JIT: за всё время — запуски, переводы, сбросы страниц, страницы «только интерпретатор»
            {
                size_t slowPages = std::count(c.jitCode.begin(), c.jitCode.end(), (uint8_t)2);
                std::fprintf(f, "jit runs %llu comp %llu inv %llu flush %llu interp-pages %zu\n", (unsigned long long)c.jitRuns,
                    (unsigned long long)c.jitCompiles, (unsigned long long)c.jitInvalidations, (unsigned long long)c.jitFlushes, slowPages);

                for (size_t pg = 0; pg < c.jitCode.size(); pg++)
                {
                    if (c.jitCode[pg] == 2) std::fprintf(f, "  interp page %08zX\n", pg << 12);
                }
            }

            if (m->hv)
            {
                // самые частые порты и обращения к устройствам в памяти
                std::fprintf(f, "hv ports:");

                for (int k = 0; k < 4; k++)
                {
                    int best = 0;
                    for (int p = 0; p < 65536; p++) if (m->hv->ports[p] > m->hv->ports[best]) best = p;
                    std::fprintf(f, " %04X=%u", best, m->hv->ports[best]);
                    m->hv->ports[best] = 0;
                }

                std::fprintf(f, "  mmio %llu last %llX  faults %llu last %llX %02X %02X %02X\n", (unsigned long long)m->hv->mmioExits, (unsigned long long)m->hv->lastMmio,
                    (unsigned long long)m->hv->guestFaults, (unsigned long long)m->hv->lastFaultRip, m->hv->lastFaultBytes[0], m->hv->lastFaultBytes[1], m->hv->lastFaultBytes[2]);
                if (m->vmsvga.enabled)
                {
                    std::fprintf(f, "  svga: %s\n", m->vmsvga.DebugState().c_str());
                }

                {
                    std::vector<std::pair<uint32_t, uint64_t>> top;

                    for (auto& kv : m->hv->ripSamples)
                    {
                        top.push_back({ kv.second, kv.first });
                    }

                    std::sort(top.rbegin(), top.rend());
                    std::fprintf(f, "  rips:");

                    for (size_t k = 0; k < top.size() && k < 14; k++)
                    {
                        std::fprintf(f, " %llX00=%u", (unsigned long long)top[k].second, top[k].first);
                    }

                    std::fprintf(f, " pages %zu\n", top.size());

                    if (top.size() > 200000)
                    {
                        m->hv->ripSamples.clear();
                    }
                }

                std::fprintf(f, "  kbc: %s\n", m->kbc.DebugState().c_str());
                {
                    std::vector<std::pair<uint64_t, uint16_t>> pt;
                    for (auto& [port, ns] : m->hv->portNs) pt.push_back({ ns, port });
                    std::sort(pt.rbegin(), pt.rend());
                    std::fprintf(f, "  port time:");
                    for (size_t k = 0; k < pt.size() && k < 6; k++) std::fprintf(f, " %04X=%llums", pt[k].second, (unsigned long long)(pt[k].first / 1000000));
                    std::fprintf(f, "\n");
                    m->hv->portNs.clear();
                }

                std::fprintf(f, "  run %llu ms outside %llu ms fast mmio %llu, exit reasons:", (unsigned long long)(m->hv->runNs / 1000000),
                    (unsigned long long)(m->hv->outsideNs / 1000000), (unsigned long long)m->hv->fastMmio);
                m->hv->runNs = m->hv->outsideNs = 0;

                for (int k = 0; k < 16; k++)
                {
                    if (m->hv->reasonCount[k]) std::fprintf(f, " %d=%llu/%llums", k, (unsigned long long)m->hv->reasonCount[k], (unsigned long long)(m->hv->outsideByReason[k] / 1000000));
                    m->hv->reasonCount[k] = 0;
                    m->hv->outsideByReason[k] = 0;
                }

                std::fprintf(f, "\n");
                std::fprintf(f, "  soft: 1F=%u 2F=%u wnd %llu prio %llu, irr", m->hv->injected[0x1F], m->hv->injected[0x2F], (unsigned long long)m->hv->windowExits, (unsigned long long)m->hv->prioArmed);

                for (int k = 0; k < 8; k++)
                {
                    std::fprintf(f, " %08X", m->lapic.Read(0x200 + 0x10 * k));
                }

                std::fprintf(f, "\n  trail:");

                for (int k = 0; k < 32; k++)
                {
                    std::fprintf(f, " %X", m->hv->trail[(m->hv->trailAt + k) & 31]);
                }

                std::fprintf(f, "\n");
                std::fprintf(f, "  irq blocked: if %llu shadow %llu pending %llu tpr %llu cr8 %llX\n", (unsigned long long)m->hv->irqBlocked[0],
                    (unsigned long long)m->hv->irqBlocked[1], (unsigned long long)m->hv->irqBlocked[2], (unsigned long long)m->hv->irqBlocked[3],
                    (unsigned long long)m->hv->lastCr8);

                // какие векторы реально вброшены в гостя за всё время (видно, доходит ли нужный IRQ)
                // счётчики НЕ сбрасываем — их читает ещё gui-тест (hv mouse)
                {
                    std::fprintf(f, "  inj:");
                    unsigned prevCount = 0xFFFFFFFFu;
                    int prevVec = -1;

                    for (int k = 0; k < 6; k++)
                    {
                        int best = -1;

                        for (int x = 0; x < 256; x++)
                        {
                            unsigned c2 = m->hv->injected[x];

                            if (!c2 || c2 > prevCount || (c2 == prevCount && x <= prevVec)) continue;

                            if (best < 0 || c2 > m->hv->injected[best]) best = x;
                        }

                        if (best < 0) break;

                        std::fprintf(f, " %02X=%u", best, m->hv->injected[best]);
                        prevCount = m->hv->injected[best];
                        prevVec = best;
                    }

                    std::fprintf(f, "\n");
                }

                // SMP: остальные процессоры (VT-x)
                if (m->cpuCount > 1)
                {
                    std::fprintf(f, "  ipi:");

                    for (int x = 0; x < 8; x++)
                    {
                        std::fprintf(f, " %d=%u/%u", x, m->ipiModes[x].load(), m->ipiHit[x].load());
                    }

                    std::fprintf(f, " last %08X hvOn %d\n", m->ipiLast.load(), m->hvOn ? 1 : 0);
                }

                for (int i = 1; i < m->cpuCount; i++)
                {
                    PcHyper* a = m->apHv[i].get();

                    if (!a) continue;

                    std::fprintf(f, "  cpu%d: exits %llu halted %d sipi %d failed %d last %X cr8 %llX blocked if %llu tpr %llu wnd %llu inj:", i,
                        (unsigned long long)a->exits, a->Halted() ? 1 : 0, m->cpus[i]->waitSipi ? 1 : 0, a->failed ? 1 : 0, a->lastExitReason,
                        (unsigned long long)a->lastCr8, (unsigned long long)a->irqBlocked[0], (unsigned long long)a->irqBlocked[3],
                        (unsigned long long)a->windowExits);

                    for (int x = 0; x < 256; x++)
                    {
                        if (a->injected[x]) std::fprintf(f, " %02X=%u", x, a->injected[x]);
                    }

                    std::fprintf(f, "\n  trail%d:", i);

                    for (int k = 0; k < 32; k++)
                    {
                        std::fprintf(f, " %X", a->trail[(a->trailAt + k) & 31]);
                    }

                    std::fprintf(f, "\n  lapic%d %s\n", i, m->lapics[i]->Debug().c_str());
                }

                std::memset(m->hv->ports, 0, sizeof(m->hv->ports));
                m->hv->mmioExits = 0;
            }

            idleSlices = 0;
            slices = 0;

            // прерывания: что замаскировано, что ждёт обработки
            std::fprintf(f, "pic imr %02X/%02X irr %02X/%02X isr %02X/%02X if=%d\nlapic %s\nioapic:", m->pic.Mask(0), m->pic.Mask(1),
                m->pic.Requests(0), m->pic.Requests(1), m->pic.InService(0), m->pic.InService(1), (c.eflags >> 9) & 1, m->lapic.Debug().c_str());

            for (int g = 0; g < 24; g++)
            {
                uint64_t r = m->ioapic.redir[g];

                if (!(r & 0x10000))
                {
                    std::fprintf(f, " %d->%02X%s%s", g, (unsigned)(r & 0xFF), (r & 0x8000) ? "L" : "E", (r & 0x4000) ? "R" : "");
                }
            }

            std::fprintf(f, "\nata1 %s\nata2 %s\nirqs:", m->ata.Debug().c_str(), m->ata2.Debug().c_str());

            for (int vct = 0; vct < 256; vct++)
            {
                if (c.irqCount[vct])
                {
                    std::fprintf(f, " %02X=%u", vct, c.irqCount[vct]);
                    c.irqCount[vct] = 0;
                }
            }

            std::fprintf(f, "\nhpet %s\n%s\n", m->hpet.Debug().c_str(), m->ac97.Debug().c_str());

            std::fprintf(f, "exceptions:");

            for (int i = 0; i < 32; i++)
            {
                if (c.exceptionCount[i])
                {
                    std::fprintf(f, " #%d=%llu", i, (unsigned long long)c.exceptionCount[i]);
                }
            }

            std::fprintf(f, " last at %04X:%08X, code:", c.lastExceptionCs, c.lastExceptionEip);

            // байты инструкции, вызвавшей последнее исключение (в реальном режиме — по сегменту)
            uint32_t at = (c.cr0 & 1) ? c.seg[PcCpu::CS].base + c.lastExceptionEip
                : ((uint32_t)c.lastExceptionCs << 4) + c.lastExceptionEip;

            for (uint32_t i = 0; i < 12 && at + i < m->ramSize; i++)
            {
                std::fprintf(f, " %02X", m->ram[at + i]);
            }

            std::fprintf(f, "\nata1 %s\nata2 %s\nirqs:", m->ata.Debug().c_str(), m->ata2.Debug().c_str());

            for (int vct = 0; vct < 256; vct++)
            {
                if (c.irqCount[vct])
                {
                    std::fprintf(f, " %02X=%u", vct, c.irqCount[vct]);
                    c.irqCount[vct] = 0;
                }
            }

            std::fprintf(f, "\nhpet %s\n", m->hpet.Debug().c_str());

            for (int v = 0; v < 32; v++)
            {
                if (!c.exceptionCount[v])
                {
                    continue;
                }

                std::fprintf(f, "first #%d at %04X:%08X:", v, c.firstCs[v], c.firstEip[v]);

                for (uint8_t b : c.firstCode[v])
                {
                    std::fprintf(f, " %02X", b);
                }

                std::fprintf(f, "\nata1 %s\nata2 %s\nirqs:", m->ata.Debug().c_str(), m->ata2.Debug().c_str());

            for (int vct = 0; vct < 256; vct++)
            {
                if (c.irqCount[vct])
                {
                    std::fprintf(f, " %02X=%u", vct, c.irqCount[vct]);
                    c.irqCount[vct] = 0;
                }
            }

            std::fprintf(f, "\nhpet %s\n", m->hpet.Debug().c_str());
            }

            std::fprintf(f, "cs:");

            for (const auto& [sel, count] : csSamples)
            {
                std::fprintf(f, " %04X=%d", sel, count);
            }

            std::fprintf(f, "\nall cs (8000 = 32-bit):");

            for (const auto& [sel, count] : allSamples)
            {
                std::fprintf(f, " %04X=%d", sel, count);
            }

            std::fprintf(f, "\nata1 %s\nata2 %s\nirqs:", m->ata.Debug().c_str(), m->ata2.Debug().c_str());

            for (int vct = 0; vct < 256; vct++)
            {
                if (c.irqCount[vct])
                {
                    std::fprintf(f, " %02X=%u", vct, c.irqCount[vct]);
                    c.irqCount[vct] = 0;
                }
            }

            std::fprintf(f, "\nhpet %s\n", m->hpet.Debug().c_str());
            csSamples.clear();

            for (int i = 0; i < 21; i++)
            {
                std::fprintf(f, " %02X", v.attr[i]);
            }

            std::fprintf(f, "\nseq:");

            for (int i = 0; i < 5; i++)
            {
                std::fprintf(f, " %02X", v.seq[i]);
            }

            std::fprintf(f, "\ncrtc:");
            for (int i = 0; i < 25; i++)
            {
                std::fprintf(f, " %02X", v.crtc[i]);
            }
            std::fprintf(f, "\ntext: BIOS %dx%d height %d, rendered %dx%d, font A %04X B %04X",
                (int)v.textColumns, (int)v.textRows, (int)v.charHeight, w, h, v.FontBase(), v.FontBase(false));

            // сколько ненулевых байтов в каждой плоскости (рисовал ли что-нибудь драйвер)
            std::fprintf(f, "\nvga writes: planar %llu, other A0000-BFFFF %llu", (unsigned long long)pcVgaPlanarWrites,
                (unsigned long long)pcVgaOtherWrites);
            std::fprintf(f, "\nplanes nonzero:");

            for (int p = 0; p < 4; p++)
            {
                int nonzero = 0;

                for (int i = 0; i < 65536; i++)
                {
                    nonzero += v.planes[p][i] != 0;
                }

                std::fprintf(f, " %d", nonzero);
            }

            std::fprintf(f, "\ngc:");

            for (int i = 0; i < 9; i++)
            {
                std::fprintf(f, " %02X", v.gc[i]);
            }

            std::fprintf(f, "\ndac 0-63:");

            for (int i = 0; i < 64; i++)
            {
                std::fprintf(f, "%s%02X%02X%02X", i % 8 ? " " : "\n  ", v.dac[i][0], v.dac[i][1], v.dac[i][2]);
            }

            std::fprintf(f, "\nmouse: ebda27 %02X handler %04X:%04X kbc enabled %d equip %04X\n", ebda[0x27],
                ebda[0x24] | ebda[0x25] << 8, ebda[0x22] | ebda[0x23] << 8, m->kbc.MouseEnabled() ? 1 : 0,
                m->ram[0x410] | m->ram[0x411] << 8);
            std::fclose(f);
        }

        if (pcTrace)
        {
            std::fflush(pcTrace);
        }

        std::ifstream keys(out / L"keys.txt");

        if (!keys)
        {
            continue;
        }

        std::string line;

        while (std::getline(keys, line))
        {
            std::istringstream s(line);
            std::string kind;

            s >> kind;

            if (kind == "k")
            {
                std::vector<uint8_t> codes;
                std::string code;

                while (s >> code)
                {
                    codes.push_back((uint8_t)std::stoul(code, nullptr, 16));
                }

                m->PressKeys(codes.data(), (int)codes.size());
            }
            else if (kind == "a")
            {
                // a <папка>: подключить общую папку на ходу, как кнопка на телефоне
                std::string folder;
                std::string error;

                s >> folder;

                if (auto disk = OpenSharedFolder(folder, m->config.sharedImage, error))
                {
                    m->QueueShared(folder, std::move(disk));
                }

                fprintf(stderr, "shared attach %s: %s\n", folder.c_str(), error.c_str());
            }
            else if (kind == "r")
            {
                // r <ширина> <высота>: как будто окно растянули (гостевые дополнения сменят разрешение)
                int rw = 0;
                int rh = 0;

                s >> rw >> rh;
                m->desiredWidth = rw;
                m->desiredHeight = rh;
            }
            else if (kind == "f" || kind == "c")
            {
                // f <образ> / c <образ>: сменить дискету / CD на ходу (пусто — вынуть); как меню на телефоне
                std::string path;
                s >> path;

                if (kind == "f")
                {
                    m->ChangeMedia(path, m->config.cdrom);
                }
                else
                {
                    m->ChangeMedia(m->config.floppy, path);
                }
            }
            else if (kind == "s")
            {
                // s save|load|suspend <папка>: снимок состояния (машина здесь стоит между порциями RunSlice)
                std::string action;
                std::string folder;
                std::string error;

                s >> action >> folder;

                m->HoldAps();
                m->HvSaveAll();

                bool ok = action == "load" ? m->LoadState(folder, error) : m->SaveState(folder, error, action != "suspend");

                m->HvLoadAll();
                m->ReleaseAps();

                if (pcTrace)
                {
                    std::fprintf(pcTrace, "snapshot %s %s: %s %s\n", action.c_str(), folder.c_str(), ok ? "ok" : "failed", error.c_str());
                    std::fflush(pcTrace);
                }
            }
            else if (kind == "h")
            {
                m->hvDrop = true;       // h: VT-x -> JIT (регистры станут видны)
            }
            else if (kind == "j")
            {
                // j 0|1: включить/выключить JIT во время headless-отладки.
                int enabled = 0;
                s >> enabled;
                m->cpu.jitEnabled = enabled != 0;

                if (pcTrace)
                {
                    std::fprintf(pcTrace, "jit %d\n", m->cpu.jitEnabled ? 1 : 0);
                    std::fflush(pcTrace);
                }
            }
            else if (kind == "r")
            {
                // r: регистры x86-64, код у RIP и стек (страницы — через Walk4, без побочных эффектов на CR2)
                PcCpu& c = m->cpu;
                auto byte = [&](uint64_t lin) -> int
                {
                    if (!c.LongMode())
                    {
                        return c.DebugByte((uint32_t)lin);
                    }

                    uint32_t saved = c.cr2;
                    uint32_t savedHigh = c.cr2High;

                    try
                    {
                        uint8_t perm = 0;
                        uint64_t phys = c.Walk4(lin, false, false, perm);

                        c.cr2 = saved;
                        c.cr2High = savedHigh;
                        return phys < m->ramSize ? m->ram[phys] : -1;
                    }
                    catch (...)
                    {
                        c.cr2 = saved;
                        c.cr2High = savedHigh;
                        return -1;
                    }
                };

                // r <адрес hex> [<байт hex>]: без размера — код вокруг адреса (-256..+64), с размером — память с адреса;
                // в файл code_<адрес>.bin (для дизассемблера и поиска на стеке)
                std::string where;

                if (s >> where)
                {
                    uint64_t a = std::stoull(where, nullptr, 16);
                    std::string length;
                    uint64_t from = a - 256;
                    uint32_t n = 320;

                    if (s >> length)
                    {
                        from = a;
                        n = std::min<uint32_t>((uint32_t)std::stoul(length, nullptr, 16), 0x100000);
                    }

                    std::vector<uint8_t> bytes(n);

                    for (uint32_t i = 0; i < n; i++)
                    {
                        int b = byte(from + i);

                        bytes[i] = (uint8_t)(b < 0 ? 0 : b);
                    }

                    std::ofstream(out / ("code_" + where + ".bin"), std::ios::binary).write((const char*)bytes.data(), n);
                    continue;
                }

                if (pcTrace)
                {
                    uint64_t rip = c.seg[PcCpu::CS].base + c.Rip();

                    std::fprintf(pcTrace, "regs rip %016llX cs %04X", (unsigned long long)c.Rip(), c.seg[PcCpu::CS].sel);

                    for (int i = 0; i < 16; i++)
                    {
                        std::fprintf(pcTrace, "%s r%d=%016llX", i % 4 ? "" : "\n ", i, (unsigned long long)c.g[i]);
                    }

                    std::fprintf(pcTrace, "\n code (-48..+32):");

                    for (int i = -48; i < 32; i++)
                    {
                        int b = byte(rip + (uint64_t)(int64_t)i);

                        std::fprintf(pcTrace, i == 0 ? " [%02X" : (b < 0 ? " --" : " %02X"), b);
                    }

                    std::fprintf(pcTrace, "\n stack:");

                    for (int i = 0; i < 400; i++)
                    {
                        uint64_t v = 0;

                        for (int k = 7; k >= 0; k--)
                        {
                            int b = byte(c.g[4] + (uint64_t)i * 8 + (uint64_t)k);

                            v = (v << 8) | (uint64_t)(b < 0 ? 0xEE : b);
                        }

                        std::fprintf(pcTrace, "%s%016llX", i % 4 ? " " : "\n  ", (unsigned long long)v);
                    }

                    std::fprintf(pcTrace, "\n");
                    std::fflush(pcTrace);
                }
            }
            else if (kind == "d")
            {
                // d <адрес hex> <байт hex> <файл>: физическая память в файл (для дизассемблера)
                std::string address;
                std::string length;
                std::string file;

                s >> address >> length >> file;

                try
                {
                    // stoull + проверка: раньше stoul падал исключением на адресах >32 бит и убивал эмулятор
                    uint64_t a64 = std::stoull(address, nullptr, 16);
                    uint32_t a = (uint32_t)a64;
                    uint32_t n = std::min<uint32_t>((uint32_t)std::stoull(length, nullptr, 16), 0x1000000);
                    std::vector<uint8_t> bytes(n);

                    m->MemRead(a, bytes.data(), n);
                    std::ofstream(out / file, std::ios::binary).write((const char*)bytes.data(), (std::streamsize)n);
                }
                catch (const std::exception&)
                {
                    if (pcTrace) { std::fprintf(pcTrace, "bad d command: %s\n", line.c_str()); std::fflush(pcTrace); }
                }
            }
            else if (kind == "v")
            {
                // v <виртуальный адрес hex> <байт hex> <файл>: память гостя через страницы текущего процесса (только VT-x)
                std::string address, length, file;
                s >> address >> length >> file;

                try
                {
                    uint64_t a = std::stoull(address, nullptr, 16);
                    uint32_t n = std::min<uint32_t>((uint32_t)std::stoull(length, nullptr, 16), 0x100000);
                    std::vector<uint8_t> bytes(n);

                    if (m->hv && m->hv->ReadVirtual(a, bytes.data(), n))
                    {
                        std::ofstream(out / file, std::ios::binary).write((const char*)bytes.data(), (std::streamsize)n);
                    }
                }
                catch (const std::exception&)
                {
                }
            }
            else if (kind == "m")
            {
                int dx = 0;
                int dy = 0;
                int buttons = 0;

                int wheel = 0;
                s >> dx >> dy >> buttons >> wheel;
                m->kbc.MoveMouse(dx, dy, wheel, (uint8_t)buttons);
            }
        }

        keys.close();
        std::filesystem::remove(out / L"keys.txt", ec);
    }

    // DIMOBOX_JITSTAT=1: какие команды блоки JIT отдали интерпретатору
    if (char* v = nullptr; _dupenv_s(&v, nullptr, "DIMOBOX_JITSTAT") == 0 && v && (std::free(v), true))
    {
        extern void PcJitPrintStepStats();
        PcJitPrintStepStats();
    }

    if (audioThread.joinable())
    {
        audioRunning = false;
        audioThread.join();
        m->speaker = nullptr;
    }

    if (pcTrace)
    {
        std::fclose(pcTrace);
        pcTrace = nullptr;
    }

    return 0;
}


int RunPcBenchmark()
{
    auto m = NewMachine();

    // цикл: сложение, запись в память, счётчик и переход
    X86Emitter e(0x7C00);
    e.Bytes({ 0xBE, 0x00, 0x10 });                       // mov si, 1000h
    e.Label("loop");
    e.Bytes({ 0x01, 0xD8 });                             // add ax, bx
    e.Bytes({ 0x89, 0x04 });                             // mov [si], ax
    e.Byte(0x46);                                        // inc si
    e.Bytes({ 0x81, 0xE6, 0xFF, 0x1F });                 // and si, 1FFFh
    e.Byte(0x43);                                        // inc bx
    e.Byte(0xEB); e.Rel8("loop");
    e.Finish();
    LoadReal(*m, e);

    const int total = 30000000;

    auto start = std::chrono::steady_clock::now();

    int done = 0;

    while (done < total)
    {
        done += m->cpu.Run(1000000);
    }

    double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();

    std::printf("PC CPU: %d instructions in %.2f s = %.1f MIPS\n", done, seconds, done / seconds / 1e6);

    // накладные расходы выборки и диспетчеризации: цикл из NOP
    {
        X86Emitter n(0x7C00);
        n.Label("loop");
        n.Bytes({ 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90 });
        n.Byte(0xEB); n.Rel8("loop");
        n.Finish();
        LoadReal(*m, n);

        auto t0 = std::chrono::steady_clock::now();
        int k = 0;

        while (k < total)
        {
            k += m->cpu.Run(1000000);
        }

        double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();

        std::printf("PC CPU (NOP loop): %.1f MIPS\n", k / s / 1e6);
    }

    // 32-битный защищённый режим, как у Windows XP: память, ALU, вызовы и переходы
    {
        X86Emitter p(0x7C00);
        p.Byte(0xFA);
        p.Bytes({ 0x0F, 0x01, 0x16 }); p.Abs16("gdtr");
        p.Bytes({ 0x0F, 0x20, 0xC0, 0x0C, 0x01, 0x0F, 0x22, 0xC0 });
        p.Bytes({ 0x66, 0xEA }); p.Abs32("pm"); p.Word(0x08);
        p.Label("pm");
        p.Bytes({ 0x66, 0xB8, 0x10, 0x00, 0x8E, 0xD8, 0x8E, 0xC0, 0x8E, 0xD0 });
        p.Byte(0xBC); p.Dword(0x90000);
        p.Byte(0xBE); p.Dword(0x20000);                                      // esi — массив
        p.Label("loop");
        p.Bytes({ 0x8B, 0x06 });                                              // mov eax, [esi]
        p.Bytes({ 0x01, 0xD8 });                                              // add eax, ebx
        p.Bytes({ 0x89, 0x06 });                                              // mov [esi], eax
        p.Bytes({ 0x8D, 0x76, 0x04 });                                        // lea esi, [esi+4]
        p.Bytes({ 0x81, 0xE6, 0xFF, 0xFF, 0x02, 0x00 });                      // and esi, 2FFFFh
        p.Byte(0xE8); p.Rel32("func");                                        // call func
        p.Bytes({ 0x85, 0xC0 });                                              // test eax, eax
        p.Byte(0x75); p.Rel8("loop");                                         // jnz loop
        p.Byte(0x43);                                                         // inc ebx
        p.Byte(0xEB); p.Rel8("loop");
        p.Label("func");
        p.Bytes({ 0x53, 0x0F, 0xB6, 0x5E, 0x01, 0x31, 0xD8, 0x5B, 0xC3 });   // push ebx; movzx ebx, byte [esi+1]; xor eax, ebx; pop ebx; ret
        p.Align(8);
        p.Label("gdt");
        p.Bytes({ 0, 0, 0, 0, 0, 0, 0, 0 });
        p.Bytes({ 0xFF, 0xFF, 0, 0, 0, 0x9A, 0xCF, 0 });
        p.Bytes({ 0xFF, 0xFF, 0, 0, 0, 0x92, 0xCF, 0 });
        p.Label("gdtr");
        p.Word(3 * 8 - 1);
        p.Abs32("gdt");
        p.Finish();
        LoadReal(*m, p);

        auto t0 = std::chrono::steady_clock::now();
        int k = 0;

        while (k < total)
        {
            k += m->cpu.Run(1000000);
        }

        double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();

        std::printf("PC CPU (32-bit protected mode): %.1f MIPS\n", k / s / 1e6);
    }

    return 0;
}


namespace
{

    // ---------------- форматы дисков, LBA48, GPT, большая память ----------------
    void TestDiskFormats()
    {
        std::string dir = (std::filesystem::temp_directory_path() / "dimobox_fmt").string();

        std::filesystem::create_directories(dir);

        std::string ddi = dir + "\\big.ddi";

        // 300 ГБ: файл — только заголовок и таблица
        Check(CreateDdiDisk(ddi, 300u * 1024), "ddi: create 300 GB image");
        Check(std::filesystem::file_size(ddi) < 4 * 1024 * 1024, "ddi: empty image is small");

        const uint64_t far = 400000000ull;     // около 190 ГБ — нужен LBA48

        {
            // Кэш: переход через 64 КиБ и блок DDI, запись поверх уже прочитанных окон,
            // вытеснение и повторное открытие. Сравниваем данные целиком, не только первый байт.
            const std::string cachePath = dir + "\\cache.ddi";
            std::vector<uint8_t> data(2u * 1024 * 1024), back(data.size());
            for (size_t i = 0; i < data.size(); i++) data[i] = (uint8_t)((i * 13) ^ (i >> 9));
            auto checkCached = [&](PcDisk& disk)
            {
                std::array<uint8_t, 4096> page{};
                for (uint32_t at = 0; at < data.size(); at += 65536)
                {
                    if (!disk.Read(at / 512, 8, page.data()) || std::memcmp(page.data(), data.data() + at, page.size()) != 0) return false;
                }
                return true;
            };
            bool ok = CreateDdiDisk(cachePath, 16);
            {
                PcDisk d;
                ok = ok && d.Open(cachePath, false) && d.Write(0, (uint32_t)(data.size() / 512), data.data());
                ok = ok && d.Read(0, (uint32_t)(back.size() / 512), back.data()) && back == data && checkCached(d);
                const uint32_t offset = 127 * 512;
                const uint32_t bytes = 260 * 512;
                std::fill(data.begin() + offset, data.begin() + offset + bytes, 0xB6);
                ok = ok && d.Write(offset / 512, bytes / 512, data.data() + offset);
                ok = ok && d.Read(0, (uint32_t)(back.size() / 512), back.data()) && back == data && checkCached(d);
                for (uint32_t i = 0; i < 128 && ok; i++)
                {
                    const uint32_t at = 8192 + i * 128;
                    ok = d.Write(at, 1, data.data()) && d.Read(at, 1, back.data());
                }
                ok = ok && d.Read(0, (uint32_t)(back.size() / 512), back.data()) && back == data && checkCached(d);
            }
            {
                PcDisk d;
                ok = ok && d.Open(cachePath, false) && d.Read(0, (uint32_t)(back.size() / 512), back.data()) && back == data && checkCached(d);
            }
            Check(ok, "ddi: cache windows, crossing writes, eviction and reopen preserve bytes");
        }

        {
            PcDisk d;

            std::vector<uint8_t> s(512 * 3);

            for (size_t i = 0; i < s.size(); i++)
            {
                s[i] = (uint8_t)(i * 7 + 1);
            }

            bool ok = d.Open(ddi, false) && d.format == PcDisk::Format::Ddi &&
                d.sectors == 300ull * 1024 * 2048 && d.Write(far, 3, s.data()) && d.Write(10, 1, s.data());

            d.Close();

            PcDisk r;

            std::vector<uint8_t> back(512 * 3), zero(512, 1);

            ok = ok && r.Open(ddi, false) && r.Read(far, 3, back.data()) && back == s && r.Read(5000, 1, zero.data());

            Check(ok && zero == std::vector<uint8_t>(512, 0), "ddi: write, reopen, read back; empty blocks are zero");
            Check(std::filesystem::file_size(ddi) < 8 * 1024 * 1024, "ddi: only touched blocks take space");
        }

        {
            auto m = NewMachine("", ddi);

            // READ SECTORS EXT (24h) по LBA 400000000 = 17D78400h
            X86Emitter e(0x7C00);
            e.Bytes({ 0xBA, 0xF6, 0x01, 0xB0, 0x40, 0xEE });                 // LBA, master
            e.Bytes({ 0xBA, 0xF2, 0x01, 0xB0, 0x00, 0xEE });                 // count, старший байт
            e.Bytes({ 0xBA, 0xF3, 0x01, 0xB0, 0x17, 0xEE });                 // LBA 24..31
            e.Bytes({ 0xBA, 0xF4, 0x01, 0xB0, 0x00, 0xEE });
            e.Bytes({ 0xBA, 0xF5, 0x01, 0xB0, 0x00, 0xEE });
            e.Bytes({ 0xBA, 0xF2, 0x01, 0xB0, 0x01, 0xEE });                 // count, младший байт
            e.Bytes({ 0xBA, 0xF3, 0x01, 0xB0, 0x00, 0xEE });                 // LBA 0..7
            e.Bytes({ 0xBA, 0xF4, 0x01, 0xB0, 0x84, 0xEE });
            e.Bytes({ 0xBA, 0xF5, 0x01, 0xB0, 0xD7, 0xEE });
            e.Bytes({ 0xBA, 0xF7, 0x01, 0xB0, 0x24, 0xEE });
            e.Label("w");
            e.Bytes({ 0xEC, 0xA8, 0x08 });
            e.Byte(0x74); e.Rel8("w");
            e.Bytes({ 0xBA, 0xF0, 0x01, 0xBF, 0x00, 0x09, 0xB9, 0x00, 0x01, 0xFC, 0xF3, 0x6D });
            e.Byte(0xF4);
            e.Finish();
            LoadReal(*m, e);
            RunSteps(*m);

            bool same = true;

            for (int i = 0; i < 512; i++)
            {
                same = same && m->ram[0x900 + i] == (uint8_t)(i * 7 + 1);
            }

            Check(same, "ata: LBA48 READ SECTORS EXT beyond 128 GB");

            // IDENTIFY: слова 100..103 — 48-битное число секторов
            X86Emitter f(0x7C00);
            f.Bytes({ 0xBA, 0xF6, 0x01, 0xB0, 0xA0, 0xEE });
            f.Bytes({ 0xBA, 0xF7, 0x01, 0xB0, 0xEC, 0xEE });
            f.Label("w");
            f.Bytes({ 0xEC, 0xA8, 0x08 });
            f.Byte(0x74); f.Rel8("w");
            f.Bytes({ 0xBA, 0xF0, 0x01, 0xBF, 0x00, 0x0C, 0xB9, 0x00, 0x01, 0xFC, 0xF3, 0x6D });
            f.Byte(0xF4);
            f.Finish();
            LoadReal(*m, f);
            RunSteps(*m);

            uint64_t total;
            uint16_t w83;

            std::memcpy(&total, m->ram + 0xC00 + 200, 8);
            std::memcpy(&w83, m->ram + 0xC00 + 166, 2);

            Check(total == 300ull * 1024 * 2048 && (w83 & 0x0400), "ata: IDENTIFY reports LBA48 size");
        }

        // GPT + FAT32 и MBR + FAT16: тома видны оболочке
        for (int k = 0; k < 2; k++)
        {
            bool gpt = k == 0;
            std::string path = dir + (gpt ? "\\gpt.ddi" : "\\mbr.vhd");

            CreateDiskImage(path, 128);

            PcDisk d;
            std::string text;

            bool ok = d.Open(path, false) && PartitionDisk(d, gpt ? "gpt" : "mbr", gpt ? "fat32" : "fat16", text);

            if (ok && gpt)
            {
                uint8_t h[512];

                d.Read(1, 1, h);

                uint32_t crc;

                std::memcpy(&crc, h + 16, 4);
                std::memset(h + 16, 0, 4);

                uint32_t c = 0xFFFFFFFF;

                for (int i = 0; i < 92; i++)
                {
                    c ^= h[i];

                    for (int b = 0; b < 8; b++)
                    {
                        c = (c >> 1) ^ (0xEDB88320 & (0 - (c & 1)));
                    }
                }

                ok = std::memcmp(h, "EFI PART", 8) == 0 && ~c == crc;

                uint8_t backup[512];

                d.Read(d.sectors - 1, 1, backup);

                ok = ok && std::memcmp(backup, "EFI PART", 8) == 0;
            }

            Check(ok, gpt ? "disk: GPT header, CRC32 and backup table" : "disk: MBR partition");

            auto volumes = OpenDiskVolumes(d);

            std::vector<uint8_t> data = { 'D', 'I', 'M', 'O' }, back;

            bool fs = volumes.size() == 1 && volumes[0]->WriteFile("\\HELLO.TXT", data) &&
                volumes[0]->ReadFile("\\HELLO.TXT", back) && back == data &&
                volumes[0]->Describe().find(gpt ? "FAT32" : "FAT16") != std::string::npos;

            Check(fs, gpt ? "disk: GPT + FAT32 volume read/write" : "disk: MBR + FAT16 volume read/write");

            volumes.clear();
            d.Close();
        }

        {
            std::string path = dir + "\\ntfs.ddi";

            CreateDiskImage(path, 256);

            PcDisk d;
            std::string text;

            bool ok = d.Open(path, false) && PartitionDisk(d, "mbr", "ntfs", text);

            uint8_t mbr[512] = {};

            d.Read(0, 1, mbr);

            Check(ok && mbr[446] == 0x80 && mbr[446 + 4] == 0x07 && mbr[510] == 0x55, "disk: MBR partition for NTFS (type 07h)");

            d.Close();
        }

        {
            // 3 ГБ ОЗУ: память выделяется лениво
            PcConfig cfg;

            cfg.ramMb = 3072;
            cfg.postDelayMs = 0;

            auto m = std::make_unique<PcMachine>(cfg);

            m->PowerOn();

            bool ok = m->ramSize == 3072u * 1024 * 1024;

            if (ok)
            {
                m->ram[m->ramSize - 16] = 0x5A;
                ok = m->ram[m->ramSize - 16] == 0x5A;
            }

            Check(ok, "memory: 3 GB guest RAM");
        }

        std::error_code ec;

        std::filesystem::remove_all(dir, ec);
    }

}


namespace
{

    // ---------------- BIOS: часы ВМ, порядок загрузки, Secure Boot, сторонний ROM ----------------
    void TestBiosOptions()
    {
        {
            PcConfig c;
            std::string o[3];

            c.bootOrder = "cd,floppy,hdd";
            c.BootSequence(o);

            bool ok = o[0] == "cd" && o[1] == "floppy" && o[2] == "hdd";

            c.bootOrder.clear();
            c.bootFirst = "hdd";
            c.BootSequence(o);

            Check(ok && o[0] == "hdd" && o[1] == "cd" && o[2] == "floppy", "bios: boot option #1..#3 order");
        }

        {
            // гость пишет час в CMOS: меняются часы ВМ, а не хоста
            auto m = NewMachine();

            m->IoWrite(0x70, 0x0B, 1);
            uint8_t b = (uint8_t)m->IoRead(0x71, 1);
            m->IoWrite(0x70, 0x0B, 1);
            m->IoWrite(0x71, (uint8_t)(b | 0x02), 1);      // 24 часа

            m->IoWrite(0x70, 0x04, 1);
            m->IoWrite(0x71, 0x05, 1);

            std::time_t now = m->GuestTime();
            std::tm t = {};

            localtime_s(&t, &now);

            m->IoWrite(0x70, 0x04, 1);
            uint8_t hour = (uint8_t)m->IoRead(0x71, 1);

            Check(t.tm_hour == 5 && hour == 0x05, "rtc: guest sets the VM clock (time offset)");

            m->config.timeOffset = 86400LL * 365;

            std::time_t later = m->GuestTime();

            Check(later - std::time(nullptr) >= 86400LL * 364, "rtc: Setup time offset moves the VM date");
        }

        std::string floppy = TempFile("dimobox_secure.img");

        WriteFile(floppy, MakeFat12Floppy());

        std::vector<uint8_t> sector(512);

        {
            FILE* f = nullptr;

            fopen_s(&f, floppy.c_str(), "rb");

            if (f)
            {
                fread(sector.data(), 1, 512, f);
                fclose(f);
            }
        }

        uint64_t h = 0xCBF29CE484222325ull;

        for (uint8_t v : sector)
        {
            h = (h ^ v) * 0x100000001B3ull;
        }

        char hash[17];

        std::snprintf(hash, sizeof(hash), "%016llx", (unsigned long long)h);

        for (int k = 0; k < 2; k++)
        {
            PcConfig cfg;

            cfg.ramMb = 16;
            cfg.floppy = floppy;
            cfg.postDelayMs = 0;
            cfg.secureBoot = true;
            cfg.secureDb = k == 0 ? "0123456789abcdef" : std::string("0123456789abcdef,") + hash;

            auto m = std::make_unique<PcMachine>(cfg);

            m->PowerOn();

            std::string screen;

            for (int i = 0; i < 80 * 25; i++)
            {
                screen += (char)m->ram[0xB8000 + i * 2];
            }

            bool booted = m->cpu.eip == 0x7C00 && m->cpu.seg[PcCpu::CS].sel == 0;

            if (k == 0)
            {
                Check(!booted && screen.find("Secure Boot Violation") != std::string::npos, "secure boot: unknown boot loader is refused");
            }
            else
            {
                Check(booted, "secure boot: enrolled boot loader starts");
            }
        }

        std::filesystem::remove(floppy);

        {
            // широкие текстовые режимы Dimobox Core
            auto m = NewMachine();

            m->bios.StartApplet(PcBios::Applet::Shell);
            m->bios.Shell().Execute("mode 132x50");

            bool wide = m->vga.textColumns == 132 && m->vga.textRows == 50 && m->vga.charHeight == 8 && m->ram[0x44A] == 132;

            m->bios.Shell().Execute("mode 128x48");

            Check(wide && m->vga.textColumns == 128 && m->vga.charHeight == 16, "core: text modes 132x50 and 128x48");
        }

        {
            // сторонний BIOS сброса, вызов VGA option ROM, INT 10h
            std::vector<uint8_t> rom(0x10000, 0xFF);

            const uint8_t reset[] = { 0xEA, 0x00, 0xE0, 0x00, 0xF0 };
            const uint8_t post[] =
            {
                0xFA,                               // cli
                0x31, 0xC0, 0x8E, 0xD0,             // ss = 0
                0xBC, 0x00, 0x7C,                   // sp = 7C00h
                0x9A, 0x03, 0x00, 0x00, 0xC0,       // call far C000:0003 (option ROM)
                0xB8, 0x41, 0x0E,                   // mov ax, 0E41h
                0xCD, 0x10,                         // int 10h
                0xF4, 0xEB, 0xFD,                   // hlt; jmp
            };

            std::memcpy(&rom[0xFFF0], reset, sizeof(reset));
            std::memcpy(&rom[0xE000], post, sizeof(post));

            std::string path = TempFile("dimobox_test_bios.rom");

            WriteFile(path, rom);

            PcConfig cfg;

            cfg.ramMb = 16;
            cfg.postDelayMs = 0;
            cfg.biosRom = path;
            cfg.firmware = "rom";

            auto m = std::make_unique<PcMachine>(cfg);

            m->PowerOn();

            bool loaded = m->externalBios && m->ram[0xC0000] == 0x55 && m->ram[0xC0001] == 0xAA;

            uint8_t sum = 0;

            for (int i = 0; i < 512; i++)
            {
                sum = (uint8_t)(sum + m->ram[0xC0000 + i]);
            }

            Check(loaded && sum == 0 && m->ReadPhysSlow(0xFFFFFFF0) == 0xEA, "bios rom: external image at F0000 and under 4 GB, VGA option ROM");

            RunSteps(*m);

            Check(m->ram[0xB8000] == 'A', "bios rom: external BIOS runs from F000:FFF0 and uses INT 10h");

            // DMA 8237: регистр адреса пишется и читается двумя байтами
            m->IoWrite(0x0C, 0, 1);
            m->IoWrite(0x02, 0x34, 1);
            m->IoWrite(0x02, 0x12, 1);
            m->IoWrite(0x0C, 0, 1);

            uint8_t lo = (uint8_t)m->IoRead(0x02, 1);
            uint8_t hi = (uint8_t)m->IoRead(0x02, 1);

            m->IoWrite(0x83, 0x5A, 1);

            Check(lo == 0x34 && hi == 0x12 && m->IoRead(0x83, 1) == 0x5A, "dma: 8237 address and page registers");

            m.reset();

            std::filesystem::remove(path);
        }
    }

}


namespace
{

    // ---------------- процессор P6: CPUID, PAE, SYSENTER/SYSEXIT, FXSAVE ----------------
    void TestCpuP6()
    {
        auto m = NewMachine();

        {
            X86Emitter e(0x7C00);
            e.Bytes({ 0x66, 0xB8, 0x01, 0x00, 0x00, 0x00 });    // mov eax, 1
            e.Bytes({ 0x0F, 0xA2 });                            // cpuid
            e.Byte(0xF4);
            e.Finish();
            LoadReal(*m, e);
            RunSteps(*m);

            uint32_t edx = m->cpu.r[PcCpu::EDX];

            Check(((m->cpu.r[PcCpu::EAX] >> 8) & 0xF) == 6 && (edx & (1u << 6)) && (edx & (1u << 11)) && (edx & (1u << 24)),
                "p6: CPUID family 6 with PAE, SEP, FXSR");
        }

        {
            // PAE: 4 КБ страница 400000h -> 100000h и 2 МБ страница 600000h -> 200000h
            X86Emitter e(0x7C00);
            EmitEnterPm(e);
            e.Byte(0xBF); e.Dword(0x20000);
            e.Bytes({ 0x31, 0xC0 });
            e.Byte(0xB9); e.Dword(3 * 1024);
            e.Bytes({ 0xF3, 0xAB });
            e.Bytes({ 0xC7, 0x05 }); e.Dword(0x20000); e.Dword(0x21001);     // PDPT[0]
            e.Bytes({ 0xC7, 0x05 }); e.Dword(0x21000); e.Dword(0x00000083);  // PD[0]: 2 МБ, 0..2 МБ
            e.Bytes({ 0xC7, 0x05 }); e.Dword(0x21010); e.Dword(0x22003);     // PD[2] -> PT
            e.Bytes({ 0xC7, 0x05 }); e.Dword(0x21018); e.Dword(0x00200083);  // PD[3]: 2 МБ
            e.Bytes({ 0xC7, 0x05 }); e.Dword(0x22000); e.Dword(0x100003);    // PT[0]
            e.Bytes({ 0x0F, 0x20, 0xE0 });                       // mov eax, cr4
            e.Byte(0x0D); e.Dword(0x20);                         // PAE
            e.Bytes({ 0x0F, 0x22, 0xE0 });
            e.Byte(0xB8); e.Dword(0x20000);
            e.Bytes({ 0x0F, 0x22, 0xD8 });                       // cr3
            e.Bytes({ 0x0F, 0x20, 0xC0 });
            e.Byte(0x0D); e.Dword(0x80000000);
            e.Bytes({ 0x0F, 0x22, 0xC0 });                       // paging on
            e.Byte(0xB8); e.Dword(0x55667788);
            e.Byte(0xA3); e.Dword(0x400000);
            e.Byte(0xB8); e.Dword(0xAABBCCDD);
            e.Byte(0xA3); e.Dword(0x600010);
            EmitMark32(e);
            EmitGdt(e);
            e.Label("tss"); e.Label("tss2");
            e.Finish();
            LoadReal(*m, e);
            RunSteps(*m);

            uint32_t a, b;

            std::memcpy(&a, m->ram + 0x100000, 4);
            std::memcpy(&b, m->ram + 0x200010, 4);

            Check(a == 0x55667788 && b == 0xAABBCCDD, "p6: PAE paging with 4 KB and 2 MB pages"); if (a != 0x55667788) Dump(*m);
        }

        {
            // SYSEXIT в кольцо 3, затем SYSENTER обратно в кольцо 0
            X86Emitter e(0x7C00);
            EmitEnterPm(e);
            e.Bytes({ 0x31, 0xD2 });                                         // xor edx, edx
            e.Byte(0xB9); e.Dword(0x174); e.Byte(0xB8); e.Dword(0x08); e.Bytes({ 0x0F, 0x30 });
            e.Byte(0xB9); e.Dword(0x175); e.Byte(0xB8); e.Dword(0x8000); e.Bytes({ 0x0F, 0x30 });
            e.Byte(0xB9); e.Dword(0x176); e.Byte(0xB8); e.Abs32("kernel"); e.Bytes({ 0x0F, 0x30 });
            e.Byte(0xB9); e.Dword(0x6000);                                   // ESP кольца 3
            e.Byte(0xBA); e.Abs32("user");                                   // EIP кольца 3
            e.Bytes({ 0x0F, 0x35 });                                         // sysexit
            e.Label("user");
            e.Byte(0xBB); e.Dword(0x77);
            e.Bytes({ 0x8C, 0xCE });                                         // mov esi, cs
            e.Bytes({ 0x0F, 0x34 });                                         // sysenter
            e.Label("kernel");
            e.Bytes({ 0x89, 0x25 }); e.Dword(0x4F4);                         // mov [4F4h], esp
            e.Bytes({ 0x31, 0xC0, 0x66, 0x8C, 0xC8 });                       // eax = cs
            e.Byte(0xA3); e.Dword(0x4F8);
            e.Bytes({ 0x89, 0x35 }); e.Dword(0x4EC);                         // mov [4ECh], esi
            EmitMark32(e);
            EmitGdt(e);
            e.Label("tss"); e.Label("tss2");
            e.Finish();
            LoadReal(*m, e);
            RunSteps(*m);

            uint32_t esp, cs, userCs;

            std::memcpy(&esp, m->ram + 0x4F4, 4);
            std::memcpy(&cs, m->ram + 0x4F8, 4);
            std::memcpy(&userCs, m->ram + 0x4EC, 4);

            Check(esp == 0x8000 && cs == 0x08 && (userCs & 0xFFFF) == 0x1B && m->cpu.r[PcCpu::EBX] == 0x77,
                "p6: SYSEXIT to ring 3 and SYSENTER back"); if (cs != 8) Dump(*m);
        }

        {
            // FXSAVE / FNINIT / FXRSTOR: стек FPU восстанавливается
            X86Emitter e(0x7C00);
            e.Bytes({ 0xD9, 0xE8 });                     // fld1
            e.Bytes({ 0xD9, 0xEB });                     // fldpi
            e.Bytes({ 0x0F, 0xAE, 0x06, 0x00, 0x08 });   // fxsave [0800h]
            e.Bytes({ 0xDB, 0xE3 });                     // fninit
            e.Bytes({ 0x0F, 0xAE, 0x0E, 0x00, 0x08 });   // fxrstor [0800h]
            e.Bytes({ 0xDF, 0x1E, 0x00, 0x05 });         // fistp word [0500h] (pi -> 3)
            e.Bytes({ 0xDF, 0x1E, 0x02, 0x05 });         // fistp word [0502h] (1)
            e.Byte(0xF4);
            e.Finish();
            LoadReal(*m, e);
            RunSteps(*m);

            uint32_t mx;

            std::memcpy(&mx, m->ram + 0x818, 4);

            Check(m->ram[0x500] == 3 && m->ram[0x502] == 1 && m->ram[0x804] == 0xC0 && mx == 0x1F80,
                "p6: FXSAVE / FXRSTOR");
        }
    }

}


namespace
{

    // ---------------- фундамент новых Windows: 16 ГБ через PAE, NX, PCI, SSE/SSE2 ----------------
    void TestFoundation()
    {
        {
            PcConfig cfg;

            cfg.ramMb = 16384;
            cfg.postDelayMs = 0;

            auto m = std::make_unique<PcMachine>(cfg);

            m->PowerOn();

            Check(m->TotalRam() == 16384ull * 1024 * 1024 && m->ramSize == 3072u * 1024 * 1024 && m->highSize == 13312ull * 1024 * 1024,
                "memory: 16 GB guest RAM (3 GB low + 13 GB above 4 GB)");

            // PAE с 36-битным адресом: линейный 400000h -> физический 2 0000 0000h (8 ГБ)
            X86Emitter e(0x7C00);
            EmitEnterPm(e);
            e.Byte(0xBF); e.Dword(0x20000);
            e.Bytes({ 0x31, 0xC0 });
            e.Byte(0xB9); e.Dword(3 * 1024);
            e.Bytes({ 0xF3, 0xAB });
            e.Bytes({ 0xC7, 0x05 }); e.Dword(0x20000); e.Dword(0x21001);
            e.Bytes({ 0xC7, 0x05 }); e.Dword(0x21000); e.Dword(0x00000083);
            e.Bytes({ 0xC7, 0x05 }); e.Dword(0x21010); e.Dword(0x22003);
            e.Bytes({ 0xC7, 0x05 }); e.Dword(0x22000); e.Dword(0x00000003);    // PTE: младшие биты адреса
            e.Bytes({ 0xC7, 0x05 }); e.Dword(0x22004); e.Dword(0x00000002);    // PTE: биты 32..35 = 2
            e.Bytes({ 0x0F, 0x20, 0xE0 });
            e.Byte(0x0D); e.Dword(0x20);
            e.Bytes({ 0x0F, 0x22, 0xE0 });
            e.Byte(0xB8); e.Dword(0x20000);
            e.Bytes({ 0x0F, 0x22, 0xD8 });
            e.Bytes({ 0x0F, 0x20, 0xC0 });
            e.Byte(0x0D); e.Dword(0x80000000);
            e.Bytes({ 0x0F, 0x22, 0xC0 });
            e.Byte(0xB8); e.Dword(0xFEEDF00D);
            e.Byte(0xA3); e.Dword(0x400010);
            e.Byte(0xA1); e.Dword(0x400010);                                  // прочитать обратно
            e.Byte(0x89); e.Byte(0xC3);                                       // mov ebx, eax
            EmitMark32(e);
            EmitGdt(e);
            e.Label("tss"); e.Label("tss2");
            e.Finish();
            LoadReal(*m, e);
            RunSteps(*m);

            uint32_t high = 0;

            if (const uint8_t* p = m->HighPtr(0x200000010ull))
            {
                std::memcpy(&high, p, 4);
            }

            Check(high == 0xFEEDF00D && m->cpu.r[PcCpu::EBX] == 0xFEEDF00D, "p6: PAE 36-bit page above 4 GB (8 GB physical)");

            // E820 сообщает память выше 4 ГБ (пятая запись)
            X86Emitter f(0x7C00);
            f.Bytes({ 0x66, 0x31, 0xDB });                                    // xor ebx, ebx
            f.Bytes({ 0x31, 0xC0, 0x8E, 0xC0 });                              // es = 0
            f.Label("next");
            f.Bytes({ 0xBF, 0x00, 0x06 });                                    // di = 600h
            f.Bytes({ 0x66, 0xB8, 0x20, 0xE8, 0x00, 0x00 });                  // eax = E820h
            f.Bytes({ 0x66, 0xB9, 0x14, 0x00, 0x00, 0x00 });                  // ecx = 20
            f.Bytes({ 0x66, 0xBA, 0x50, 0x41, 0x4D, 0x53 });                  // edx = 'SMAP'
            f.Bytes({ 0xCD, 0x15 });
            f.Bytes({ 0x66, 0x83, 0xFB, 0x07 });                              // cmp ebx, 7 (последняя — выше 4 ГБ)
            f.Byte(0x75); f.Rel8("next");
            f.Bytes({ 0xBF, 0x00, 0x06 });
            f.Bytes({ 0x66, 0xB8, 0x20, 0xE8, 0x00, 0x00 });
            f.Bytes({ 0x66, 0xB9, 0x14, 0x00, 0x00, 0x00 });
            f.Bytes({ 0x66, 0xBA, 0x50, 0x41, 0x4D, 0x53 });
            f.Bytes({ 0xCD, 0x15 });
            f.Byte(0xF4);
            f.Finish();
            LoadReal(*m, f);
            m->cpu.eflags |= 0x200;
            RunSteps(*m);

            uint64_t base, length;

            std::memcpy(&base, m->ram + 0x600, 8);
            std::memcpy(&length, m->ram + 0x608, 8);

            Check(base == 0x100000000ull && length == 13312ull * 1024 * 1024, "bios: E820 reports memory above 4 GB");
        }

        {
            auto m = NewMachine();

            // NX: EFER.NXE, страница с XD; переход на неё даёт #PF с битом I/D
            X86Emitter e(0x7C00);
            EmitEnterPm(e);
            e.Bytes({ 0x0F, 0x01, 0x1D }); e.Abs32("idtr");
            e.Byte(0xBF); e.Dword(0x20000);
            e.Bytes({ 0x31, 0xC0 });
            e.Byte(0xB9); e.Dword(3 * 1024);
            e.Bytes({ 0xF3, 0xAB });
            e.Bytes({ 0xC7, 0x05 }); e.Dword(0x20000); e.Dword(0x21001);
            e.Bytes({ 0xC7, 0x05 }); e.Dword(0x21000); e.Dword(0x00000083);
            e.Bytes({ 0xC7, 0x05 }); e.Dword(0x21010); e.Dword(0x22003);
            e.Bytes({ 0xC7, 0x05 }); e.Dword(0x22000); e.Dword(0x00100003);    // 400000h -> 100000h
            e.Bytes({ 0xC7, 0x05 }); e.Dword(0x22004); e.Dword(0x80000000);    // XD
            e.Bytes({ 0xC6, 0x05 }); e.Dword(0x100000); e.Byte(0xC3);          // ret на странице
            e.Byte(0xB9); e.Dword(0xC0000080);
            e.Bytes({ 0x31, 0xD2 });
            e.Byte(0xB8); e.Dword(0x800);
            e.Bytes({ 0x0F, 0x30 });                                         // EFER.NXE
            e.Bytes({ 0x0F, 0x20, 0xE0 });
            e.Byte(0x0D); e.Dword(0x20);
            e.Bytes({ 0x0F, 0x22, 0xE0 });
            e.Byte(0xB8); e.Dword(0x20000);
            e.Bytes({ 0x0F, 0x22, 0xD8 });
            e.Bytes({ 0x0F, 0x20, 0xC0 });
            e.Byte(0x0D); e.Dword(0x80000000);
            e.Bytes({ 0x0F, 0x22, 0xC0 });
            e.Byte(0xB8); e.Dword(0x400000);
            e.Bytes({ 0xFF, 0xD0 });                                         // call eax
            e.Byte(0xF4);
            e.Label("pf");
            e.Byte(0x5B);                                                    // код ошибки
            e.Bytes({ 0x89, 0x1D }); e.Dword(0x4FC);
            e.Bytes({ 0x0F, 0x20, 0xD3 });
            e.Bytes({ 0x89, 0x1D }); e.Dword(0x4F8);
            EmitMark32(e);
            EmitGdt(e);
            e.Label("tss"); e.Label("tss2");
            e.Align(8);
            e.Label("idt");
            for (int i = 0; i < 15; i++)
            {
                EmitGate(e, "pf", 0);
            }
            e.Label("idtr"); e.Word(15 * 8 - 1); e.Abs32("idt");
            e.Finish();
            LoadReal(*m, e);
            RunSteps(*m);

            uint32_t err, cr2;

            std::memcpy(&err, m->ram + 0x4FC, 4);
            std::memcpy(&cr2, m->ram + 0x4F8, 4);

            Check(cr2 == 0x400000 && (err & 0x11) == 0x11, "p6: NX (EFER.NXE) blocks execution, #PF with I/D bit"); if (cr2 != 0x400000) Dump(*m);
        }

        {
            auto m = NewMachine();

            // PCI: чтение ID хост-моста через CF8h/CFCh и поиск IDE через PCI BIOS
            m->IoWrite(0xCF8, 0x80000000, 4);
            uint32_t bridge = m->IoRead(0xCFC, 4);

            m->IoWrite(0xCF8, 0x80000908, 4);       // 01.1, регистр 08h: класс
            uint32_t ideClass = m->IoRead(0xCFC, 4) >> 8;

            m->IoWrite(0xCF8, 0x80003800, 4);       // устройства 7 нет (5 — HD Audio, 6 — AC'97)
            uint32_t none = m->IoRead(0xCFC, 4);

            X86Emitter e(0x7C00);
            e.Bytes({ 0xB8, 0x02, 0xB1 });          // ax = B102h
            e.Bytes({ 0xB9, 0x11, 0x71 });          // cx = 7111h (PIIX4 IDE)
            e.Bytes({ 0xBA, 0x86, 0x80 });          // dx = 8086h
            e.Bytes({ 0x31, 0xF6 });                // si = 0
            e.Bytes({ 0xCD, 0x1A });
            e.Byte(0xF4);
            e.Finish();
            LoadReal(*m, e);
            m->cpu.eflags |= 0x200;
            RunSteps(*m);

            Check(bridge == 0x12378086 && ideClass == 0x010180 && none == 0xFFFFFFFF &&
                m->cpu.Reg8(3) == 0x09 && !m->cpu.Flag(PcCpu::FlagCF), "pci: 440FX bridge, PIIX4 IDE, PCI BIOS find device");
        }

        {
            auto m = NewMachine();

            // SSE2: включить OSFXSR, сложить float и целые, сравнить, преобразовать
            X86Emitter e(0x7C00);
            e.Bytes({ 0x0F, 0x20, 0xE0, 0x66, 0x0D, 0x00, 0x02, 0x00, 0x00, 0x0F, 0x22, 0xE0 });   // cr4 |= OSFXSR
            e.Bytes({ 0x0F, 0x10, 0x06, 0x00, 0x08 });          // movups xmm0, [800h]
            e.Bytes({ 0x0F, 0x10, 0x0E, 0x10, 0x08 });          // movups xmm1, [810h]
            e.Bytes({ 0x0F, 0x58, 0xC1 });                      // addps xmm0, xmm1
            e.Bytes({ 0x0F, 0x11, 0x06, 0x00, 0x09 });          // movups [900h], xmm0
            e.Bytes({ 0x66, 0x0F, 0x6F, 0x16, 0x20, 0x08 });    // movdqa xmm2, [820h]
            e.Bytes({ 0x66, 0x0F, 0xFE, 0xD2 });                // paddd xmm2, xmm2
            e.Bytes({ 0x66, 0x0F, 0x7E, 0xD0 });                // movd eax, xmm2
            e.Bytes({ 0x66, 0x0F, 0xEF, 0xDB });                // pxor xmm3, xmm3
            e.Bytes({ 0xF3, 0x0F, 0x2C, 0x1E, 0x00, 0x09 });    // cvttss2si ebx, [900h]
            e.Bytes({ 0x0F, 0x2F, 0xC1 });                      // comiss xmm0, xmm1 (CF=0: xmm0 >= xmm1)
            e.Byte(0xF4);
            e.Finish();
            LoadReal(*m, e);

            const float a[4] = { 1.5f, 2.0f, 3.0f, 4.0f };
            const float b[4] = { 10.0f, 20.0f, 30.0f, 40.0f };
            const uint32_t ints[4] = { 7, 8, 9, 10 };

            std::memcpy(m->ram + 0x800, a, 16);
            std::memcpy(m->ram + 0x810, b, 16);
            std::memcpy(m->ram + 0x820, ints, 16);

            RunSteps(*m);

            float sum[4];

            std::memcpy(sum, m->ram + 0x900, 16);

            Check(sum[0] == 11.5f && sum[3] == 44.0f && m->cpu.r[PcCpu::EAX] == 14 && m->cpu.r[PcCpu::EBX] == 11 &&
                !m->cpu.Flag(PcCpu::FlagCF), "sse: MOVUPS, ADDPS, MOVDQA, PADDD, MOVD, CVTTSS2SI, COMISS");

            // без CR4.OSFXSR инструкции SSE дают #UD; CPUID сообщает SSE2 только с настройкой
            m->config.cpuSse = true;

            X86Emitter f(0x7C00);
            f.Bytes({ 0x66, 0xB8, 0x01, 0x00, 0x00, 0x00, 0x0F, 0xA2, 0xF4 });
            f.Finish();
            LoadReal(*m, f);
            RunSteps(*m);

            Check((m->cpu.r[PcCpu::EDX] & (1u << 26)) && (m->cpu.r[PcCpu::EDX] & (1u << 25)), "sse: CPUID reports SSE/SSE2 when enabled for the VM");
        }
    }

}


namespace
{

    // ---------------- ACPI, управление питанием, локальный APIC и I/O APIC ----------------
    void TestAcpiApic()
    {
        auto m = NewMachine();

        auto sum = [&](uint32_t at, uint32_t length)
        {
            uint8_t s = 0;

            for (uint32_t i = 0; i < length; i++)
            {
                s = (uint8_t)(s + m->ram[at + i]);
            }

            return s;
        };

        auto u32 = [&](uint32_t at) { uint32_t v; std::memcpy(&v, m->ram + at, 4); return v; };

        // RSDP -> RSDT -> FADT -> DSDT, MADT
        bool rsdp = std::memcmp(m->ram + 0xE0000, "RSD PTR ", 8) == 0 && sum(0xE0000, 20) == 0 && sum(0xE0000, 36) == 0;

        uint32_t rsdt = u32(0xE0000 + 16);
        uint32_t fadt = u32(rsdt + 36);
        uint32_t madt = u32(rsdt + 40);
        uint32_t dsdt = u32(fadt + 40);

        bool tables = rsdp && std::memcmp(m->ram + rsdt, "RSDT", 4) == 0 && sum(rsdt, u32(rsdt + 4)) == 0 &&
            std::memcmp(m->ram + fadt, "FACP", 4) == 0 && sum(fadt, 244) == 0 &&
            std::memcmp(m->ram + madt, "APIC", 4) == 0 && sum(madt, u32(madt + 4)) == 0 &&
            std::memcmp(m->ram + dsdt, "DSDT", 4) == 0 && sum(dsdt, u32(dsdt + 4)) == 0;

        Check(tables, "acpi: RSDP, RSDT, FADT, MADT, DSDT with valid checksums");

        // AML: верхние объекты DSDT (Scope, Name, Scope) точно заполняют таблицу
        auto pkgLength = [&](uint32_t at, uint32_t& value)
        {
            uint8_t b0 = m->ram[at];
            int count = b0 >> 6;

            value = count ? (b0 & 0x0F) : (b0 & 0x3F);

            for (int i = 0; i < count; i++)
            {
                value |= (uint32_t)m->ram[at + 1 + i] << (4 + 8 * i);
            }
        };

        uint32_t end = dsdt + u32(dsdt + 4);
        uint32_t at = dsdt + 36;
        uint32_t length;
        bool aml = m->ram[at] == 0x10;

        pkgLength(at + 1, length);
        at += 1 + length;                                       // Scope(\_PR)

        aml = aml && m->ram[at] == 0x08 && std::memcmp(m->ram + at + 1, "\\_S5_", 5) == 0 && m->ram[at + 6] == 0x12;
        pkgLength(at + 7, length);
        at += 7 + length;                                       // Name(\_S5, Package)

        aml = aml && m->ram[at] == 0x10;
        pkgLength(at + 1, length);
        at += 1 + length;                                       // Scope(\_SB)

        std::string text((const char*)m->ram + dsdt, u32(dsdt + 4));

        Check(aml && at == end && text.find("PCI0") != std::string::npos && text.find("KBD_") != std::string::npos,
            "acpi: DSDT AML structure (\\_PR, \\_S5, \\_SB.PCI0 with ISA devices)");

        // PM-таймер 3,58 МГц, включение ACPI через SMI_CMD, выключение S5
        uint32_t t0 = m->IoRead(0x608, 4);

        std::this_thread::sleep_for(std::chrono::milliseconds(20));

        uint32_t t1 = m->IoRead(0x608, 4);

        m->IoWrite(0xB2, 0xF1, 1);

        bool sci = (m->IoRead(0x604, 2) & 1) != 0;

        Check(t1 - t0 > 3579545 / 100 && t1 - t0 < 3579545 / 5 && sci, "acpi: PM timer 3.58 MHz and ACPI enable via SMI_CMD");

        m->IoWrite(0x604, (5 << 10) | (1 << 13), 2);

        Check(m->powerOffRequested.load(), "acpi: S5 sleep state powers the machine off");

        // I/O APIC: IRQ 1 -> вектор 41h через локальный APIC
        m->MmioWrite32(0xFEE000F0, 0x1FF);                      // APIC включён программно
        m->MmioWrite32(0xFEC00000, 0x12);
        m->MmioWrite32(0xFEC00010, 0x41);                       // вход 1: вектор 41h, не замаскирован

        uint32_t version;

        m->MmioWrite32(0xFEC00000, 0x01);
        m->MmioRead32(0xFEC00010, version);

        m->RaiseIrq(1);

        bool routed = m->IrqPending() && m->AcknowledgeIrq() == 0x41;

        m->MmioWrite32(0xFEE000B0, 0);                          // EOI

        Check(routed && (version & 0xFF) == 0x11 && !m->lapic.Pending(), "apic: I/O APIC routes IRQ 1 to the local APIC (vector 41h), EOI");

        // таймер APIC: однократный, деление 1, 1000 тактов шины (10 мкс)
        m->MmioWrite32(0xFEE003E0, 0x0B);
        m->MmioWrite32(0xFEE00320, 0x42);
        m->MmioWrite32(0xFEE00380, 1000);

        std::this_thread::sleep_for(std::chrono::milliseconds(2));

        m->lapic.Update();

        uint32_t current;

        m->MmioRead32(0xFEE00390, current);

        Check(m->IrqPending() && m->AcknowledgeIrq() == 0x42 && current == 0, "apic: local APIC timer interrupt (vector 42h)");

        // программа читает регистр версии APIC через MMIO и CPUID сообщает APIC
        X86Emitter e(0x7C00);
        e.Bytes({ 0x66, 0xB8, 0x01, 0x00, 0x00, 0x00, 0x0F, 0xA2 });         // cpuid
        e.Bytes({ 0x66, 0x89, 0xD7 });                                     // mov edi, edx
        e.Bytes({ 0xB9, 0x1B, 0x00, 0x66, 0x31, 0xC9, 0xB1, 0x1B, 0x0F, 0x32 }); // rdmsr 1Bh
        e.Byte(0xF4);
        e.Finish();
        LoadReal(*m, e);
        RunSteps(*m);

        Check((m->cpu.r[PcCpu::EDI] & (1u << 9)) && (m->cpu.r[PcCpu::EAX] & 0xFFFFF000) == 0xFEE00000 && (m->cpu.r[PcCpu::EAX] & 0x900) == 0x900,
            "apic: CPUID APIC bit and IA32_APIC_BASE MSR");

        // MMX: movq, paddw, pmullw, psrlq, movd, emms
        X86Emitter x(0x7C00);
        x.Bytes({ 0x0F, 0x6F, 0x06, 0x00, 0x08 });          // movq mm0, [800h]
        x.Bytes({ 0x0F, 0x6F, 0x0E, 0x08, 0x08 });          // movq mm1, [808h]
        x.Bytes({ 0x0F, 0xFD, 0xC1 });                      // paddw mm0, mm1
        x.Bytes({ 0x0F, 0x7F, 0x06, 0x10, 0x08 });          // movq [810h], mm0
        x.Bytes({ 0x0F, 0xD5, 0xC1 });                      // pmullw mm0, mm1
        x.Bytes({ 0x0F, 0x73, 0xD0, 0x10 });                // psrlq mm0, 16
        x.Bytes({ 0x0F, 0x7E, 0xC3 });                      // movd ebx, mm0
        x.Bytes({ 0x0F, 0x77 });                            // emms
        x.Byte(0xF4);
        x.Finish();
        LoadReal(*m, x);

        const uint16_t wa[4] = { 1, 2, 3, 4 };
        const uint16_t wb[4] = { 10, 20, 30, 40 };

        std::memcpy(m->ram + 0x800, wa, 8);
        std::memcpy(m->ram + 0x808, wb, 8);

        RunSteps(*m);

        uint16_t sumw[4];

        std::memcpy(sumw, m->ram + 0x810, 8);

        // (11,22,33,44) * (10,20,30,40) = (110,440,990,1760); >> 16 бит: младшие слова 440, 990
        Check(sumw[0] == 11 && sumw[3] == 44 && m->cpu.r[PcCpu::EBX] == (440u | (990u << 16)) && m->cpu.fpu.tag[0] == 3,
            "mmx: MOVQ, PADDW, PMULLW, PSRLQ, MOVD, EMMS");

        // MMX: логические PXOR, PAND, POR, PANDN (ими считает CRC драйвер ReFS.sys Windows 8.1)
        X86Emitter lg(0x7C00);
        lg.Bytes({ 0x0F, 0x6F, 0x06, 0x00, 0x08 });         // movq mm0, [800h]
        lg.Bytes({ 0x0F, 0x6F, 0x0E, 0x08, 0x08 });         // movq mm1, [808h]
        lg.Bytes({ 0x0F, 0x6F, 0xD0 });                     // movq mm2, mm0
        lg.Bytes({ 0x0F, 0xEF, 0xD1 });                     // pxor mm2, mm1
        lg.Bytes({ 0x0F, 0x6F, 0xD8 });                     // movq mm3, mm0
        lg.Bytes({ 0x0F, 0xDB, 0xD9 });                     // pand mm3, mm1
        lg.Bytes({ 0x0F, 0x6F, 0xE0 });                     // movq mm4, mm0
        lg.Bytes({ 0x0F, 0xEB, 0xE1 });                     // por mm4, mm1
        lg.Bytes({ 0x0F, 0xDF, 0xC1 });                     // pandn mm0, mm1
        lg.Bytes({ 0x0F, 0x7F, 0x16, 0x10, 0x08 });         // movq [810h], mm2
        lg.Bytes({ 0x0F, 0x7F, 0x1E, 0x18, 0x08 });         // movq [818h], mm3
        lg.Bytes({ 0x0F, 0x7F, 0x26, 0x20, 0x08 });         // movq [820h], mm4
        lg.Bytes({ 0x0F, 0x7F, 0x06, 0x28, 0x08 });         // movq [828h], mm0
        lg.Bytes({ 0x0F, 0x77 });                           // emms
        lg.Byte(0xF4);
        lg.Finish();
        LoadReal(*m, lg);

        const uint64_t la = 0xF0F0FF00AA551234ull;
        const uint64_t lb = 0x0FF0F0F05555FF00ull;

        std::memcpy(m->ram + 0x800, &la, 8);
        std::memcpy(m->ram + 0x808, &lb, 8);

        RunSteps(*m);

        uint64_t lr[4];

        std::memcpy(lr, m->ram + 0x810, 32);

        Check(lr[0] == (la ^ lb) && lr[1] == (la & lb) && lr[2] == (la | lb) && lr[3] == (~la & lb),
            "mmx: PXOR, PAND, POR, PANDN");
    }

}


namespace
{

    // ---------------- virtio-gpu: драйвер на коленке — очередь, ресурс 4x4, копирование, кадр ----------------
    void TestVirtioGpu()
    {
        PcConfig cfg;
        cfg.ramMb = 32;
        cfg.postDelayMs = 0;
        cfg.vga = "virtio";

        auto m = std::make_unique<PcMachine>(cfg);
        m->PowerOn();
        PcCpu& c = m->cpu;
        const uint32_t base = PcVirtioGpu::Base;

        bool pciOk = (m->pci.ReadConfig(0, PcVirtioGpu::Devfn, 0, 4) == 0x10501AF4u) && (m->pci.Bar(PcVirtioGpu::Devfn, 0) & ~0xFu) == base;

        // признаки: VERSION_1; состояние ACK|DRIVER|FEATURES_OK, очередь 0, затем DRIVER_OK
        c.PhysWrite8(base + 0x14, 1 | 2);
        c.PhysWrite32(base + 0x08, 1);
        c.PhysWrite32(base + 0x0C, 1);
        c.PhysWrite8(base + 0x14, 1 | 2 | 8);

        const uint32_t desc = 0x10000, avail = 0x11000, used = 0x12000, req = 0x20000, resp = 0x21000, pix = 0x30000;

        c.PhysWrite16(base + 0x16, 0);
        c.PhysWrite16(base + 0x18, 16);
        c.PhysWrite32(base + 0x20, desc); c.PhysWrite32(base + 0x24, 0);
        c.PhysWrite32(base + 0x28, avail); c.PhysWrite32(base + 0x2C, 0);
        c.PhysWrite32(base + 0x30, used); c.PhysWrite32(base + 0x34, 0);
        c.PhysWrite16(base + 0x1C, 1);
        c.PhysWrite8(base + 0x14, 1 | 2 | 8 | 4);

        uint16_t idx = 0;

        // одна команда: запрос (len байт) -> ответ (24 байта), тип ответа
        auto send = [&](const std::vector<uint32_t>& words) -> uint32_t
        {
            for (size_t i = 0; i < words.size(); i++) c.PhysWrite32(req + (uint32_t)i * 4, words[i]);

            uint8_t d0[16] = {}, d1[16] = {};
            uint64_t a0 = req, a1 = resp;
            uint32_t l0 = (uint32_t)words.size() * 4, l1 = 24 + 16 * 24;
            uint16_t f0 = 1, n0 = 1, f1 = 2;
            std::memcpy(d0, &a0, 8); std::memcpy(d0 + 8, &l0, 4); std::memcpy(d0 + 12, &f0, 2); std::memcpy(d0 + 14, &n0, 2);
            std::memcpy(d1, &a1, 8); std::memcpy(d1 + 8, &l1, 4); std::memcpy(d1 + 12, &f1, 2);
            m->MemWrite(desc, d0, 16);
            m->MemWrite(desc + 16, d1, 16);

            c.PhysWrite16(avail + 4 + (idx % 16) * 2, 0);
            idx++;
            c.PhysWrite16(avail + 2, idx);
            c.PhysWrite16(base + 0x3000, 0);         // уведомление очереди 0

            return c.PhysRead32(resp);
        };

        uint32_t info = send({ 0x0100, 0, 0, 0, 0, 0 });
        uint32_t width = c.PhysRead32(resp + 24 + 8);

        uint32_t create = send({ 0x0101, 0, 0, 0, 0, 0, 1, 2, 4, 4 });           // ресурс 1, B8G8R8X8, 4x4

        for (uint32_t i = 0; i < 16; i++) c.PhysWrite32(pix + i * 4, 0x00102030u + i);

        uint32_t attach = send({ 0x0106, 0, 0, 0, 0, 0, 1, 1, pix, 0, 64, 0 });
        uint32_t transfer = send({ 0x0105, 0, 0, 0, 0, 0, 0, 0, 4, 4, 0, 0, 1, 0 });
        uint32_t scanout = send({ 0x0103, 0, 0, 0, 0, 0, 0, 0, 4, 4, 0, 1 });

        std::vector<uint32_t> px(16);
        int w = 0, h = 0;
        bool shown = m->virtioGpu.Displaying();

        if (shown) m->virtioGpu.Render(px.data(), w, h);

        uint16_t usedIdx = (uint16_t)c.PhysRead16(used + 2);


        Check(pciOk && info == 0x1101 && width == m->virtioGpu.displayWidth && create == 0x1100 && attach == 0x1100 && transfer == 0x1100 &&
            scanout == 0x1100 && usedIdx == 5 && shown && w == 4 && h == 4 && px[5] == (0xFF000000u | 0x00102035u),
            "virtio-gpu: display info, 2D resource, transfer and scanout");
    }


    // ---------------- VMware SVGA II: версия, режим 64x32x32, FIFO: копирование прямоугольника и FENCE ----------------
    void TestVmsvga()
    {
        PcConfig cfg;
        cfg.ramMb = 32;
        cfg.postDelayMs = 0;
        cfg.vga = "vmsvga";

        auto m = std::make_unique<PcMachine>(cfg);
        m->PowerOn();

        const uint16_t io = PcVmsvga::IoBase;
        auto reg = [&](uint32_t index, uint32_t value) { m->IoWrite(io, index, 4); m->IoWrite((uint16_t)(io + 1), value, 4); };
        auto get = [&](uint32_t index) { m->IoWrite(io, index, 4); return m->IoRead((uint16_t)(io + 1), 4); };

        bool pciOk = m->pci.ReadConfig(0, 0x10, 0, 4) == 0x040515ADu && (m->pci.Bar(0x10, 0) & ~3u) == io &&
            (m->pci.Bar(0x10, 1) & ~0xFu) == m->lfb;

        reg(0, 0x90000002u);
        bool idOk = get(0) == 0x90000002u;

        reg(2, 64);
        reg(3, 32);
        reg(7, 32);
        reg(1, 1);
        uint32_t pitch = get(12);
        bool modeOk = m->vga.vbe.enabled && m->vga.vbe.width == 64 && m->vga.vbe.height == 32 && pitch == 256;

        // FIFO: регистры 0..290, команды с 1164-го байта
        uint32_t fifo = get(18);
        uint32_t min = 291 * 4, max = PcVmsvga::FifoSize;
        PcCpu& c = m->cpu;

        c.PhysWrite32(fifo + 0, min);
        c.PhysWrite32(fifo + 4, max);
        c.PhysWrite32(fifo + 8, min);
        c.PhysWrite32(fifo + 12, min);
        reg(20, 1);

        // пиксель (1,1) -> копия 2x2 в (10,5)
        c.PhysWrite32(m->lfb + 1 * pitch + 1 * 4, 0x00ABCDEFu);
        const uint32_t cmds[] = { 3, 0, 0, 9, 4, 2, 2, 30, 77 };
        uint32_t at = min;

        for (uint32_t v : cmds)
        {
            c.PhysWrite32(fifo + at, v);
            at += 4;
        }

        c.PhysWrite32(fifo + 8, at);
        reg(21, 1);

        bool copyOk = c.PhysRead32(m->lfb + 5 * pitch + 10 * 4) == 0x00ABCDEFu;
        bool fifoOk = c.PhysRead32(fifo + 12) == at && c.PhysRead32(fifo + 24) == 77 && get(22) == 0;

        reg(1, 0);
        bool offOk = !m->vga.vbe.enabled;

        if (!(pciOk && idOk && modeOk && copyOk && fifoOk && offOk))
        {
            std::printf("  vmsvga: pci %d id %d mode %d copy %d fifo %d off %d (bar0 %08X bar1 %08X lfb %08X pitch %u fifo %08X)\n", pciOk, idOk, modeOk,
                copyOk, fifoOk, offOk, m->pci.Bar(0x10, 0), m->pci.Bar(0x10, 1), m->lfb, pitch, fifo);
        }

        Check(pciOk && idOk && modeOk && copyOk && fifoOk && offOk, "VMware SVGA II: mode set, FIFO rect copy and fence");
    }


    // ---------------- Dimobox GPU: гость включает режим 64x32x32 и пишет 2D-команды в кольцо ----------------
    // смена дискеты на ходу: гость должен увидеть линию смены носителя (int13 15h/16h)
    void TestFloppyChange()
    {
        namespace fs = std::filesystem;
        const fs::path a = fs::temp_directory_path() / "dimobox_floppy_a.img";
        const fs::path b = fs::temp_directory_path() / "dimobox_floppy_b.img";
        {
            std::vector<uint8_t> zero(1474560, 0);
            for (const fs::path& p : { a, b })
            {
                std::ofstream f(p, std::ios::binary);
                f.write((const char*)zero.data(), zero.size());
            }
        }

        PcConfig cfg;
        cfg.ramMb = 32;
        cfg.postDelayMs = 0;
        auto m = std::make_unique<PcMachine>(cfg);
        m->PowerOn();
        m->floppy[0].Open(a.string(), true);
        m->floppy[0].path = a.string();

        auto call13 = [&](uint8_t ah, uint32_t addr)
        {
            m->ram[Mark] = 0;
            X86Emitter e(0x7C00);
            e.Bytes({ 0xB4, ah });                          // mov ah, функция
            e.Bytes({ 0xB2, 0x00 });                        // mov dl, 0 (A:)
            e.Bytes({ 0xCD, 0x13 });                        // int 13h
            e.Bytes({ 0x88, 0x26 }); e.Word((uint16_t)addr); // mov [addr], ah
            e.Bytes({ 0xC6, 0x06 }); e.Word((uint16_t)Mark); e.Byte(1);
            e.Bytes({ 0xEB, 0xFE });                        // jmp $
            e.Finish();
            LoadReal(*m, e);
            RunSteps(*m);
            return m->ram[addr];
        };

        Check(call13(0x15, 0x1000) == 0x02, "floppy: дисковод с линией смены");
        Check(call13(0x16, 0x1001) == 0x00, "floppy: смены не было");
        m->ChangeMedia(b.string(), "");
        m->ApplyMedia();
        Check(call13(0x16, 0x1002) == 0x01, "floppy: смена носителя видна гостю");
        Check(call13(0x16, 0x1003) == 0x00, "floppy: флаг смены сброшен");
        m->ChangeMedia("", "");
        m->ApplyMedia();
        Check(call13(0x16, 0x1004) == 0x06, "floppy: пустой дисковод");
        Check(call13(0x15, 0x1005) == 0x02, "floppy: привод есть, носителя нет");

        std::error_code ec;
        fs::remove(a, ec);
        fs::remove(b, ec);
    }

    void TestDimoboxGpu()
    {
        PcConfig cfg;
        cfg.ramMb = 32;
        cfg.postDelayMs = 0;
        cfg.vga = "dimobox";

        auto m = std::make_unique<PcMachine>(cfg);
        m->PowerOn();

        uint16_t io = (uint16_t)(m->pci.Bar(0x10, 1) & ~3u);
        bool pciOk = m->pci.ReadConfig(0, 0x10, 0, 4) == 0x0001D1B0u && m->pci.ReadConfig(0, 0x10, 0x08, 4) >> 8 == 0x030000u &&
            io == m->dgpu.ioBase && (m->pci.Bar(0x10, 0) & ~0xFu) == m->lfb;

        const uint32_t ring = 0x20000, src = 0x21000;
        const uint32_t cmds[] =
        {
            0x00060001, 0, 0, 64, 32, 0x00102030,           // FILL весь кадр
            0x00060001, 4, 4, 8, 8, 0x00FF0000,             // FILL красный квадрат 8x8 в (4,4)
            0x00070002, 4, 4, 40, 10, 8, 8,                 // COPY квадрата в (40,10)
            0x00080008, src, 0, 8, 60, 30, 2, 2,            // BLIT_GUEST 2x2 из памяти гостя в (60,30)
            0x00010000,                                     // NOP
            0x00020004, 0x1234                              // FENCE
        };
        const uint32_t pixels2x2[] = { 0x00010203, 0x00040506, 0x00070809, 0x000A0B0C };
        const uint32_t tail = (uint32_t)sizeof(cmds);

        {
            X86Emitter e(0x7C00);
            EmitEnterPm(e);

            auto out = [&](uint32_t port, uint32_t value)
            {
                e.Byte(0xBA); e.Dword(port);                // mov edx, port
                e.Byte(0xB8); e.Dword(value);               // mov eax, value
                e.Byte(0xEF);                               // out dx, eax
            };
            auto reg = [&](uint32_t index, uint32_t value) { out(io, index); out(io + 4u, value); };
            auto store = [&](uint32_t address, uint32_t value)
            {
                e.Bytes({ 0xC7, 0x05 }); e.Dword(address); e.Dword(value);     // mov dword [address], value
            };

            reg(PcDimoboxGpu::RegWidth, 64);
            reg(PcDimoboxGpu::RegHeight, 32);
            reg(PcDimoboxGpu::RegBpp, 32);
            reg(PcDimoboxGpu::RegEnable, 1);
            reg(PcDimoboxGpu::RegIrqMask, 0);
            reg(PcDimoboxGpu::RegRingLo, ring);
            reg(PcDimoboxGpu::RegRingHi, 0);
            reg(PcDimoboxGpu::RegRingSize, 4096);

            for (uint32_t i = 0; i < 4; i++)
            {
                store(src + (i / 2) * 8 + (i % 2) * 4, pixels2x2[i]);
            }

            for (uint32_t i = 0; i < sizeof(cmds) / 4; i++)
            {
                store(ring + i * 4, cmds[i]);
            }

            out(io + 8u, tail);                             // звонок: новый хвост кольца
            EmitMark32(e);
            EmitGdt(e);
            e.Label("tss"); e.Label("tss2");
            e.Finish();
            LoadReal(*m, e);
            RunSteps(*m);
        }

        auto get = [&](uint32_t index) { m->IoWrite(io, index, 4); return m->IoRead((uint16_t)(io + 4), 4); };

        bool ran = m->ram[Mark] != 0;
        bool modeOk = m->dgpu.On() && m->vga.vbe.enabled && m->vga.vbe.width == 64 && m->vga.vbe.height == 32 &&
            get(PcDimoboxGpu::RegPitch) == 256 && get(PcDimoboxGpu::RegId) == PcDimoboxGpu::Magic;
        bool ringOk = get(PcDimoboxGpu::RegRingHead) == tail && get(PcDimoboxGpu::RegFence) == 0x1234 &&
            get(PcDimoboxGpu::RegError) == 0 && get(PcDimoboxGpu::RegCommands) == 6 && (m->IoRead((uint16_t)(io + 12), 4) & PcDimoboxGpu::IrqFence);

        // ожидаемый кадр
        std::vector<uint32_t> expect(64 * 32, 0xFF102030u);

        for (int y = 0; y < 8; y++)
        {
            for (int x = 0; x < 8; x++)
            {
                expect[(4 + y) * 64 + 4 + x] = 0xFFFF0000u;
                expect[(10 + y) * 64 + 40 + x] = 0xFFFF0000u;
            }
        }

        for (int i = 0; i < 4; i++)
        {
            expect[(30 + i / 2) * 64 + 60 + i % 2] = 0xFF000000u | pixels2x2[i];
        }

        std::vector<uint32_t> frame(PcMaxFrameWidth * 64);
        int w = 0, h = 0;
        RenderPcScreen(*m, frame.data(), w, h, false);
        bool frameOk = w == 64 && h == 32 && std::equal(expect.begin(), expect.end(), frame.begin());

        // неверная команда: ошибка, но кольцо идёт дальше
        m->cpu.PhysWrite32(ring + tail, 0x00010077);
        m->IoWrite((uint16_t)(io + 8), tail + 4, 4);
        bool errorOk = get(PcDimoboxGpu::RegError) == PcDimoboxGpu::ErrBadCommand && get(PcDimoboxGpu::RegRingHead) == tail + 4;

        m->IoWrite(io, PcDimoboxGpu::RegEnable, 4);
        m->IoWrite((uint16_t)(io + 4), 0, 4);
        bool offOk = !m->vga.vbe.enabled;

        if (!(pciOk && ran && modeOk && ringOk && frameOk && errorOk && offOk))
        {
            std::printf("  dimobox gpu: pci %d ran %d mode %d ring %d frame %d error %d off %d (io %04X head %u fence %X err %u cmds %u %dx%d)\n",
                pciOk, ran, modeOk, ringOk, frameOk, errorOk, offOk, io, get(PcDimoboxGpu::RegRingHead), get(PcDimoboxGpu::RegFence),
                get(PcDimoboxGpu::RegError), get(PcDimoboxGpu::RegCommands), w, h);
        }

        Check(pciOk && ran && modeOk && ringOk && frameOk && errorOk && offOk, "Dimobox GPU: guest sets mode, ring FILL/COPY/BLIT/FENCE, frame matches");
    }

    // Dimobox GPU, 3D: кольцо с командами SVGA3D — поверхность-цель 64x32, буфер вершин из памяти гостя (GMR D1B0xxxx),
    // контекст, очистка, треугольник (фиксированный конвейер, POSITIONT + цвет), PRESENT в кадр карты
    void TestDimoboxGpu3d()
    {
        PcConfig cfg;
        cfg.ramMb = 32;
        cfg.postDelayMs = 0;
        cfg.vga = "dimobox";

        auto m = std::make_unique<PcMachine>(cfg);
        m->PowerOn();

        const uint16_t io = m->dgpu.ioBase;
        auto set = [&](uint32_t index, uint32_t value) { m->IoWrite(io, index, 4); m->IoWrite((uint16_t)(io + 4), value, 4); };
        auto get = [&](uint32_t index) { m->IoWrite(io, index, 4); return m->IoRead((uint16_t)(io + 4), 4); };

        set(PcDimoboxGpu::RegWidth, 64);
        set(PcDimoboxGpu::RegHeight, 32);
        set(PcDimoboxGpu::RegBpp, 32);
        set(PcDimoboxGpu::RegEnable, 1);

        const uint32_t ring = 0x20000, verts = 0x22000;
        set(PcDimoboxGpu::RegRingLo, ring);
        set(PcDimoboxGpu::RegRingHi, 0);
        set(PcDimoboxGpu::RegRingSize, 4096);

        // вершины: x, y, z, rhw (float) + цвет ARGB; по часовой стрелке на экране
        auto fbits = [](float f) { uint32_t u; std::memcpy(&u, &f, 4); return u; };
        const uint32_t vdata[] =
        {
            fbits(8), fbits(4), fbits(0.5f), fbits(1), 0xFF00FF00u,
            fbits(56), fbits(4), fbits(0.5f), fbits(1), 0xFF00FF00u,
            fbits(32), fbits(28), fbits(0.5f), fbits(1), 0xFF00FF00u,
        };
        const uint32_t vbytes = (uint32_t)sizeof(vdata);
        m->MemWrite(verts, vdata, vbytes);

        std::vector<uint32_t> cmds;
        auto cmd3d = [&](uint32_t id, std::initializer_list<uint32_t> body)
        {
            cmds.push_back(PcDimoboxGpu::Cmd3d | (uint32_t)(body.size() + 2) << 16);
            cmds.push_back(id);
            cmds.insert(cmds.end(), body);
        };

        cmd3d(1040, { 1, 0, 2, 1, 0, 0, 0, 0, 0, 64, 32, 1 });                     // SURFACE_DEFINE 1: A8R8G8B8 64x32
        cmd3d(1040, { 2, 1u << 4, 37, 1, 0, 0, 0, 0, 0, vbytes, 1, 1 });           // SURFACE_DEFINE 2: буфер вершин
        cmd3d(1045, { 7 });                                                        // CONTEXT_DEFINE 7
        cmd3d(1050, { 7, 2, 1, 0, 0 });                                            // SETRENDERTARGET цвет 0 = 1
        cmd3d(1055, { 7, 0, 0, 64, 32 });                                          // SETVIEWPORT
        cmd3d(1057, { 7, 1, 0xFF000080u, fbits(1), 0 });                           // CLEAR цвет
        cmd3d(1044, { PcDimoboxGpu::GmrPhys, verts, vbytes, 2, 0, 0, 1,            // SURFACE_DMA память гостя -> 2
            0, 0, 0, vbytes, 1, 1, 0, 0, 0 });
        cmd3d(1049, { 7, 35, 3 });                                                 // CULLMODE = BACK (D3DCULL_CCW): треугольник по часовой виден
        cmd3d(1063, { 7, 2, 1,                                                     // DRAW_PRIMITIVES: 2 описания, 1 диапазон
            3, 0, 9, 0, 2, 0, 20, 0, 0,                                            //   FLOAT4 POSITIONT
            4, 0, 10, 0, 2, 16, 20, 0, 0,                                          //   D3DCOLOR COLOR0
            1, 1, 0xFFFFFFFFu, 0, 0, 0, 0 });                                      //   список треугольников, 1 шт.
        cmd3d(1058, { 1, 0, 0, 64, 32, 0, 0 });                                    // PRESENT в кадр
        cmds.push_back(0x00020004);                                                // FENCE
        cmds.push_back(0x3D);

        m->MemWrite(ring, cmds.data(), cmds.size() * 4);
        const uint32_t tail = (uint32_t)cmds.size() * 4;
        m->IoWrite((uint16_t)(io + 8), tail, 4);

        bool capsOk = (get(PcDimoboxGpu::RegCaps) & PcDimoboxGpu::Cap3d) != 0;
        bool ringOk = get(PcDimoboxGpu::RegRingHead) == tail && get(PcDimoboxGpu::RegFence) == 0x3D && get(PcDimoboxGpu::RegError) == 0;

        std::vector<uint32_t> frame(PcMaxFrameWidth * 64);
        int w = 0, h = 0;
        RenderPcScreen(*m, frame.data(), w, h, false);

        auto at = [&](int x, int y) { return frame[(size_t)y * w + x] | 0xFF000000u; };
        uint32_t inside = w == 64 ? at(32, 10) : 0, outside = w == 64 ? at(2, 30) : 0, corner = w == 64 ? at(60, 2) : 0;
        int green = 0;

        for (int y = 0; w == 64 && y < 32; y++)
        {
            for (int x = 0; x < 64; x++)
            {
                green += at(x, y) == 0xFF00FF00u;
            }
        }

        // площадь треугольника 48*24/2 = 576 точек; GL и программный растеризатор могут разойтись на краях
        bool frameOk = w == 64 && h == 32 && inside == 0xFF00FF00u && outside == 0xFF000080u && corner == 0xFF000080u &&
            green > 500 && green < 650;
        bool countsOk = m->dgpu.svga3d.draws == 1 && m->dgpu.svga3d.presents == 1 && m->dgpu.svga3d.dmas == 1;

        if (!(capsOk && ringOk && frameOk && countsOk))
        {
            std::printf("  dimobox gpu 3d: caps %d ring %d frame %d counts %d (head %u err %u %dx%d inside %08X outside %08X corner %08X green %d)\n",
                capsOk, ringOk, frameOk, countsOk, get(PcDimoboxGpu::RegRingHead), get(PcDimoboxGpu::RegError), w, h, inside, outside, corner, green);
        }

        Check(capsOk && ringOk && frameOk && countsOk, "Dimobox GPU 3D: ring SVGA3D surface/DMA/clear/triangle/present, frame matches");

        if (frameOk)
        {
            // Обрезка: источник (32,10) должен попасть в (0,0), соседние пиксели не меняются.
            const uint32_t clipped[] = { 1, uint32_t(-2), uint32_t(-1), 3, 2, 30, 9 };
            m->dgpu.svga3d.Command(1058, clipped, sizeof(clipped));
            RenderPcScreen(*m, frame.data(), w, h, false);
            Check(at(0, 0) == inside && at(1, 0) == outside && at(32, 10) == inside, "Dimobox GPU 3D: PRESENT clips a negative destination");
        }

        // тот же треугольник через вершинный шейдер vs_2_0 (координаты отсечения) и отсечение задних граней, как в играх
        const uint32_t cdata[] =
        {
            fbits(-0.75f), fbits(0.75f), fbits(0.5f), fbits(1), 0xFF00FF00u,
            fbits(0.75f), fbits(0.75f), fbits(0.5f), fbits(1), 0xFF00FF00u,
            fbits(0.0f), fbits(-0.75f), fbits(0.5f), fbits(1), 0xFF00FF00u,
        };
        m->MemWrite(verts, cdata, vbytes);

        cmds.clear();
        cmd3d(1057, { 7, 1, 0xFF000080u, fbits(1), 0 });                           // CLEAR цвет
        cmd3d(1044, { PcDimoboxGpu::GmrPhys, verts, vbytes, 2, 0, 0, 1,
            0, 0, 0, vbytes, 1, 1, 0, 0, 0 });
        cmd3d(1059, { 7, 5, 1,                                                     // SHADER_DEFINE vs 5
            0xFFFE0200u,                                                           //   vs_2_0
            0x0200001Fu, 0x80000000u, 0x900F0000u,                                 //   dcl_position v0
            0x0200001Fu, 0x8000000Au, 0x900F0001u,                                 //   dcl_color v1
            0x02000001u, 0xC00F0000u, 0x90E40000u,                                 //   mov oPos, v0
            0x02000001u, 0xD00F0000u, 0x90E40001u,                                 //   mov oD0, v1
            0x0000FFFFu });
        cmd3d(1061, { 7, 1, 5 });                                                  // SET_SHADER vs 5
        cmd3d(1063, { 7, 2, 1,
            3, 0, 0, 0, 2, 0, 20, 0, 0,                                            //   FLOAT4 POSITION
            4, 0, 10, 0, 2, 16, 20, 0, 0,                                          //   D3DCOLOR COLOR0
            1, 1, 0xFFFFFFFFu, 0, 0, 0, 0 });
        cmd3d(1058, { 1, 0, 0, 64, 32, 0, 0 });
        cmds.push_back(0x00020004);
        cmds.push_back(0x3E);

        m->MemWrite(ring + tail, cmds.data(), cmds.size() * 4);
        const uint32_t tail2 = tail + (uint32_t)cmds.size() * 4;
        m->IoWrite((uint16_t)(io + 8), tail2, 4);

        RenderPcScreen(*m, frame.data(), w, h, false);
        green = 0;

        for (int y = 0; w == 64 && y < 32; y++)
        {
            for (int x = 0; x < 64; x++)
            {
                green += at(x, y) == 0xFF00FF00u;
            }
        }

        inside = w == 64 ? at(32, 10) : 0;
        bool vsOk = get(PcDimoboxGpu::RegFence) == 0x3E && inside == 0xFF00FF00u && green > 500 && green < 650;

        if (!vsOk)
        {
            std::printf("  dimobox gpu 3d vs: fence %X err %u inside %08X green %d\n", get(PcDimoboxGpu::RegFence), get(PcDimoboxGpu::RegError), inside, green);
        }

        Check(vsOk, "Dimobox GPU 3D: vs_2_0 triangle clockwise with back-face culling stays visible");

        // Fixed function: TEXCOORD4, a negative U outside a non-power-of-two
        // texture, then a second stage reading COLOR1 through an argument.
        auto send = [&](uint32_t id, std::initializer_list<uint32_t> body)
        {
            m->dgpu.svga3d.Command(id, body.begin(), (uint32_t)body.size() * 4);
        };
        send(1045, { 8 });
        send(1050, { 8, 2, 1, 0, 0 });
        send(1055, { 8, 0, 0, 64, 32 });
        send(1040, { 3, 1u << 4, 37, 1, 0, 0, 0, 0, 0, 96, 1, 1 });
        send(1040, { 4, 0, 2, 1, 0, 0, 0, 0, 0, 3, 1, 1 });
        const uint32_t texels[] = { 0xFF400000u, 0xFF004000u, 0xFF000040u };
        m->MemWrite(verts + 256, texels, sizeof(texels));
        send(1044, { PcDimoboxGpu::GmrPhys, verts + 256, 12, 4, 0, 0, 1, 0, 0, 0, 3, 1, 1, 0, 0, 0 });
        send(1051, { 8, 0, 1, 4, 0, 14, 4, 0, 8, 1, 0, 9, 3 });
        auto textured = [&](float u)
        {
            const uint32_t data[] = {
                fbits(8), fbits(4), fbits(0.5f), fbits(1), 0xFFFFFFFFu, 0xFF102030u, fbits(u), fbits(0.5f),
                fbits(56), fbits(4), fbits(0.5f), fbits(1), 0xFFFFFFFFu, 0xFF102030u, fbits(u), fbits(0.5f),
                fbits(32), fbits(28), fbits(0.5f), fbits(1), 0xFFFFFFFFu, 0xFF102030u, fbits(u), fbits(0.5f),
            };
            m->MemWrite(verts, data, sizeof(data));
            send(1044, { PcDimoboxGpu::GmrPhys, verts, 96, 3, 0, 0, 1, 0, 0, 0, 96, 1, 1, 0, 0, 0 });
            send(1063, { 8, 4, 1,
                3, 0, 9, 0, 3, 0, 32, 0, 0,
                4, 0, 10, 0, 3, 16, 32, 0, 0,
                4, 0, 10, 1, 3, 20, 32, 0, 0,
                1, 0, 5, 4, 3, 24, 32, 0, 0,
                1, 1, 0xFFFFFFFFu, 0, 0, 0, 0 });
            send(1058, { 1, 0, 0, 64, 32, 0, 0 });
            RenderPcScreen(*m, frame.data(), w, h, false);
            return w == 64 && h == 32 ? at(32, 10) : 0u;
        };
        Check(textured(-0.125f) == 0xFF000040u, "Dimobox GPU 3D: TEXCOORD4 and negative wrap on 3x1 texture");
        send(1051, { 8, 0, 8, 2 });
        Check(textured(-0.125f) == 0xFF400000u, "Dimobox GPU 3D: mirror at negative U");
        send(1051, { 8, 0, 8, 1, 0, 11, 2 });
        Check(textured(0) == 0xFF200020u, "Dimobox GPU 3D: bilinear filtering across wrap seam");
        send(1051, { 8, 1, 2, 5, 1, 3, 5 });
        Check(textured(0) == 0xFF302050u, "Dimobox GPU 3D: second stage adds COLOR1 without SPECULARENABLE");
        send(1057, { 8, 1, 0xFF223344u, fbits(1), 0 });
        send(1049, { 8, 47, 2 });
        Check(textured(0) == 0xFF222044u, "Dimobox GPU 3D: masked write preserves red and blue");
    }

    // ---------------- HPET, AHCI, Sound Blaster 16, OPL3, NE2000 + NAT, DISPI, fw_cfg ----------------
    void TestDevices()
    {
        std::string hddPath = TempFile("dimobox_ahci.img");

        std::vector<uint8_t> image(4 * 1024 * 1024, 0);

        for (size_t i = 0; i < image.size(); i++)
        {
            image[i] = (uint8_t)(i / 512 + i);
        }

        WriteFile(hddPath, image);

        PcConfig cfg;

        cfg.ramMb = 32;
        cfg.hdd = hddPath;
        cfg.postDelayMs = 0;
        cfg.sataMode = "ahci";
        cfg.nic = "ne2000";

        auto m = std::make_unique<PcMachine>(cfg);

        m->PowerOn();

        // HPET: счётчик идёт, таймер 2 срабатывает на входе 20 I/O APIC
        {
            uint32_t caps;

            m->MmioRead32(0xFED00000, caps);
            m->MmioWrite32(0xFED00010, 1);                  // включить

            uint32_t c0, c1;

            m->MmioRead32(0xFED000F0, c0);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            m->MmioRead32(0xFED000F0, c1);

            m->MmioWrite32(0xFEE000F0, 0x1FF);
            m->MmioWrite32(0xFEC00000, 0x10 + 20 * 2);
            m->MmioWrite32(0xFEC00010, 0x51);               // вход 20 -> вектор 51h

            m->MmioWrite32(0xFED00140, (20u << 9) | (1u << 2));       // таймер 2: вход 20, разрешён
            m->MmioWrite32(0xFED00148, c1 + 1000);
            m->MmioWrite32(0xFED0014C, 0);

            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            m->hpet.Update();

            Check((caps & 0xFFFF0000) == 0x80860000 && c1 - c0 > 20000 && m->IrqPending() && m->AcknowledgeIrq() == 0x51,
                "hpet: 10 MHz counter and comparator interrupt through the I/O APIC");

            m->MmioWrite32(0xFEE000B0, 0);
        }

        // AHCI: IDENTIFY и READ DMA EXT через список команд
        {
            uint32_t abar = m->pci.Bar(0x18, 5) & ~0xFFFu;
            uint32_t cap, ssts;

            m->MmioRead32(abar + 0x00, cap);
            m->MmioRead32(abar + 0x128, ssts);

            const uint32_t clb = 0x200000, fb = 0x201000, ct = 0x202000, buf = 0x210000;

            m->MmioWrite32(abar + 0x04, 0x80000002);        // AE + IE
            m->MmioWrite32(abar + 0x100, clb);
            m->MmioWrite32(abar + 0x108, fb);
            m->MmioWrite32(abar + 0x114, 0xFFFFFFFF);       // все прерывания порта
            m->MmioWrite32(abar + 0x118, 0x11);             // FRE + ST

            auto issue = [&](uint8_t command, uint64_t lba, uint16_t count, uint32_t bytes)
            {
                uint8_t header[32] = {};
                uint32_t dw0 = 5 | (1u << 16);

                std::memcpy(header, &dw0, 4);
                std::memcpy(header + 8, &ct, 4);
                m->MemWrite(clb, header, 32);

                uint8_t fis[64] = { 0x27, 0x80, command, 0, (uint8_t)lba, (uint8_t)(lba >> 8), (uint8_t)(lba >> 16), 0x40,
                    (uint8_t)(lba >> 24), 0, 0, 0, (uint8_t)count, (uint8_t)(count >> 8) };

                m->MemWrite(ct, fis, 64);

                uint32_t prd[4] = { buf, 0, 0, bytes - 1 };

                m->MemWrite(ct + 0x80, prd, 16);
                m->MmioWrite32(abar + 0x138, 1);
            };

            issue(0xEC, 0, 1, 512);

            uint16_t id[256];

            m->MemRead(buf, id, 512);

            uint32_t is;

            m->MmioRead32(abar + 0x110, is);

            bool identify = (id[83] & 0x0400) && (id[100] | (id[101] << 16)) == 8192 && (is & 1);

            m->MmioWrite32(abar + 0x110, is);
            issue(0x25, 7, 2, 1024);

            std::vector<uint8_t> got(1024);

            m->MemRead(buf, got.data(), 1024);

            uint32_t ci, tfd;

            m->MmioRead32(abar + 0x138, ci);
            m->MmioRead32(abar + 0x120, tfd);

            Check(cap & (1u << 18) && (ssts & 0xF) == 3 && identify && std::memcmp(got.data(), image.data() + 7 * 512, 1024) == 0 &&
                ci == 0 && (tfd & 0xFF) == 0x50, "ahci: IDENTIFY and READ DMA EXT through the command list and PRDT");
        }

        // Sound Blaster 16: сброс DSP, версия, 8-битный DMA и прерывание конца блока
        {
            m->IoWrite(0x226, 1, 1);
            m->IoWrite(0x226, 0, 1);

            bool reset = (m->IoRead(0x22E, 1) & 0x80) && m->IoRead(0x22A, 1) == 0xAA;

            m->IoWrite(0x22C, 0xE1, 1);

            uint8_t major = (uint8_t)m->IoRead(0x22A, 1);
            uint8_t minor = (uint8_t)m->IoRead(0x22A, 1);

            // DMA 1: 4000h, 1000 байт, однократно
            for (int i = 0; i < 1000; i++)
            {
                m->ram[0x4000 + i] = (uint8_t)(128 + 100 * ((i / 20) % 2 ? 1 : -1));
            }

            m->IoWrite(0x0A, 0x05, 1);                      // маска канала 1
            m->IoWrite(0x0C, 0, 1);
            m->IoWrite(0x0B, 0x49, 1);                      // одиночный, чтение, канал 1
            m->IoWrite(0x02, 0x00, 1);
            m->IoWrite(0x02, 0x40, 1);
            m->IoWrite(0x03, (1000 - 1) & 0xFF, 1);
            m->IoWrite(0x03, (1000 - 1) >> 8, 1);
            m->IoWrite(0x83, 0x00, 1);
            m->IoWrite(0x0A, 0x01, 1);                      // снять маску

            m->pic.Write(0x21, 0x00);                       // все IRQ разрешены

            m->IoWrite(0x22C, 0x40, 1);
            m->IoWrite(0x22C, 256 - 1000000 / 44100, 1);    // ~44 кГц
            m->IoWrite(0x22C, 0xD1, 1);
            m->IoWrite(0x22C, 0x14, 1);
            m->IoWrite(0x22C, (1000 - 1) & 0xFF, 1);
            m->IoWrite(0x22C, (1000 - 1) >> 8, 1);

            m->sb16.Update();

            for (int i = 0; i < 20 && !m->IrqPending(); i++)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                m->sb16.Update();
            }

            bool irq = m->IrqPending() && m->AcknowledgeIrq() == 0x08 + 5;

            m->pic.Write(0x20, 0x20);

            std::vector<short> out(2048, 0);

            m->sb16.Mix(out.data(), (int)out.size(), 44100);

            int peak = 0;

            for (short s : out)
            {
                peak = std::max(peak, std::abs((int)s));
            }

            Check(reset && major == 4 && minor == 5 && irq && peak > 3000, "sb16: DSP reset, version 4.05, 8-bit DMA playback with IRQ 5");

            // AdLib: таймеры для обнаружения и звук ноты
            m->IoWrite(0x388, 0x04, 1); m->IoWrite(0x389, 0x60, 1);
            m->IoWrite(0x388, 0x04, 1); m->IoWrite(0x389, 0x80, 1);

            uint8_t s1 = (uint8_t)m->IoRead(0x388, 1);

            m->IoWrite(0x388, 0x02, 1); m->IoWrite(0x389, 0xFF, 1);
            m->IoWrite(0x388, 0x04, 1); m->IoWrite(0x389, 0x21, 1);

            std::this_thread::sleep_for(std::chrono::milliseconds(2));

            uint8_t s2 = (uint8_t)m->IoRead(0x388, 1);

            // нота 440 Гц на канале 0
            const uint8_t regs[][2] = { { 0x20, 0x01 }, { 0x40, 0x10 }, { 0x60, 0xF0 }, { 0x80, 0x77 },
                { 0x23, 0x01 }, { 0x43, 0x00 }, { 0x63, 0xF0 }, { 0x83, 0x77 }, { 0xA0, 0x98 }, { 0xB0, 0x31 } };

            for (const auto& r : regs)
            {
                m->IoWrite(0x388, r[0], 1);
                m->IoWrite(0x389, r[1], 1);
            }

            std::fill(out.begin(), out.end(), (short)0);
            m->sb16.Mix(out.data(), (int)out.size(), 44100);

            peak = 0;

            for (short s : out)
            {
                peak = std::max(peak, std::abs((int)s));
            }

            Check((s1 & 0xE0) == 0 && (s2 & 0xE0) == 0xC0 && peak > 500, "opl2: AdLib detection timers and FM note output");

            // OPL3: биты 1..2 состояния = 0; режим OPL3 (105h = 1), нота на канале 9 (второй банк, 38Ah/38Bh), влево+вправо
            {
                uint8_t st = (uint8_t)m->IoRead(0x388, 1);

                m->IoWrite(0x388, 0xB0, 1); m->IoWrite(0x389, 0x00, 1);      // канал 0 — отпустить
                m->IoWrite(0x38A, 0x05, 1); m->IoWrite(0x38B, 0x01, 1);

                const uint8_t regs3[][2] = { { 0x20, 0x01 }, { 0x40, 0x10 }, { 0x60, 0xF0 }, { 0x80, 0x77 },
                    { 0x23, 0x01 }, { 0x43, 0x00 }, { 0x63, 0xF0 }, { 0x83, 0x77 }, { 0xC0, 0x30 }, { 0xA0, 0x98 }, { 0xB0, 0x31 } };

                for (const auto& r : regs3)
                {
                    m->IoWrite(0x38A, r[0], 1);
                    m->IoWrite(0x38B, r[1], 1);
                }

                std::vector<short> skip(44100);
                m->sb16.Mix(skip.data(), (int)skip.size(), 44100);       // канал 0 затухает

                std::fill(out.begin(), out.end(), (short)0);
                m->sb16.Mix(out.data(), (int)out.size(), 44100);

                int peak3 = 0;

                for (short v : out)
                {
                    peak3 = std::max(peak3, std::abs((int)v));
                }

                Check((st & 0x06) == 0 && peak3 > 500, "opl3: chip detection and note on the second register bank");

                m->IoWrite(0x38A, 0xB0, 1); m->IoWrite(0x38B, 0x00, 1);
                m->IoWrite(0x38A, 0x05, 1); m->IoWrite(0x38B, 0x00, 1);
            }
        }

        // DISPI (VGA Bochs): 800x600x32
        {
            m->IoWrite(0x1CE, 0, 2);

            uint16_t id = (uint16_t)m->IoRead(0x1CF, 2);

            const uint16_t set[][2] = { { 4, 0 }, { 1, 800 }, { 2, 600 }, { 3, 32 }, { 4, 0x41 } };

            for (const auto& s : set)
            {
                m->IoWrite(0x1CE, s[0], 2);
                m->IoWrite(0x1CF, s[1], 2);
            }

            Check(id == 0xB0C5 && m->vga.vbe.enabled && m->vga.vbe.width == 800 && m->vga.vbe.pitch == 3200,
                "vga: Bochs DISPI mode 800x600x32 (for UEFI and drivers)");

            // fw_cfg: подпись QEMU
            m->IoWrite(0x510, 0, 2);

            char sig[5] = {};

            for (int i = 0; i < 4; i++)
            {
                sig[i] = (char)m->IoRead(0x511, 1);
            }

            Check(std::string(sig) == "QEMU", "fw_cfg: signature and data port");
        }

        // NE2000 + NAT: MAC из PROM, ARP и DHCP от «шлюза»
        {
            uint16_t io = m->net.base;

            m->IoWrite(io + 0x1F, 0, 1);
            m->IoRead(io + 0x1F, 1);                        // сброс

            m->IoWrite(io + 0x00, 0x21, 1);                 // стоп, страница 0
            m->IoWrite(io + 0x0E, 0x49, 1);                 // DCR: 16 бит
            m->IoWrite(io + 0x0A, 12, 1);
            m->IoWrite(io + 0x0B, 0, 1);
            m->IoWrite(io + 0x08, 0, 1);
            m->IoWrite(io + 0x09, 0, 1);
            m->IoWrite(io + 0x00, 0x0A, 1);                 // удалённое чтение

            uint8_t mac[6];

            for (int i = 0; i < 6; i++)
            {
                mac[i] = (uint8_t)m->IoRead(io + 0x10, 2);
            }

            m->IoWrite(io + 0x01, 0x46, 1);                 // PSTART
            m->IoWrite(io + 0x02, 0x80, 1);                 // PSTOP
            m->IoWrite(io + 0x03, 0x46, 1);                 // BNRY
            m->IoWrite(io + 0x0C, 0x04, 1);                 // приём широковещательных
            m->IoWrite(io + 0x0F, 0x3F, 1);
            m->IoWrite(io + 0x00, 0x61, 1);                 // страница 1
            m->IoWrite(io + 0x07, 0x47, 1);                 // CURR
            m->IoWrite(io + 0x00, 0x22, 1);                 // старт

            // ARP: кто 10.0.2.2?
            std::vector<uint8_t> arp(42, 0);

            std::memset(arp.data(), 0xFF, 6);
            std::memcpy(arp.data() + 6, mac, 6);
            arp[12] = 0x08; arp[13] = 0x06; arp[15] = 1; arp[16] = 0x08; arp[18] = 6; arp[19] = 4; arp[21] = 1;
            std::memcpy(arp.data() + 22, mac, 6);
            arp[38] = 10; arp[39] = 0; arp[40] = 2; arp[41] = 2;

            // передача: записать кадр в 4000h удалённым DMA и TXP
            m->IoWrite(io + 0x0A, 42, 1);
            m->IoWrite(io + 0x0B, 0, 1);
            m->IoWrite(io + 0x08, 0x00, 1);
            m->IoWrite(io + 0x09, 0x40, 1);
            m->IoWrite(io + 0x00, 0x12, 1);

            for (size_t i = 0; i < arp.size(); i += 2)
            {
                m->IoWrite(io + 0x10, arp[i] | (arp[i + 1] << 8), 2);
            }

            m->IoWrite(io + 0x04, 0x40, 1);
            m->IoWrite(io + 0x05, 60, 1);
            m->IoWrite(io + 0x06, 0, 1);
            m->IoWrite(io + 0x00, 0x26, 1);                 // TXP

            std::this_thread::sleep_for(std::chrono::milliseconds(3));
            m->net.Update();

            uint8_t isr = (uint8_t)m->IoRead(io + 0x07, 1);

            // прочитать принятый кадр со страницы 47h
            m->IoWrite(io + 0x0A, 64, 1);
            m->IoWrite(io + 0x0B, 0, 1);
            m->IoWrite(io + 0x08, 0x00, 1);
            m->IoWrite(io + 0x09, 0x47, 1);
            m->IoWrite(io + 0x00, 0x0A, 1);

            std::vector<uint8_t> rx(64);

            for (size_t i = 0; i < rx.size(); i += 2)
            {
                uint16_t w = (uint16_t)m->IoRead(io + 0x10, 2);

                rx[i] = (uint8_t)w;
                rx[i + 1] = (uint8_t)(w >> 8);
            }

            // заголовок 4 байта, затем кадр: ARP-ответ (тип 0806h, операция 2) от 52:54:00:12:35:02
            bool reply = (isr & 0x03) == 0x03 && rx[4 + 12] == 0x08 && rx[4 + 13] == 0x06 && rx[4 + 21] == 2 &&
                rx[4 + 6] == 0x52 && rx[4 + 11] == 0x02;

            Check(mac[0] == 0x52 && mac[5] == 0x56 && reply, "net: NE2000 PROM MAC, transmit, NAT answers ARP for the gateway");

            Check(PcNatSelfTest(), "net: NAT TCP connection from the guest to a host server, data both ways");
        }

        // все строки интерфейса на 10 языках: буквы без «?» в шрифте экрана (оболочка, BIOS)
        {
            std::string badText;
            int bad = Lang::CheckScreenText(&badText);
            if (bad) std::printf("    lang: %s", badText.c_str());
            Check(bad == 0, "lang: every UI string in every language maps to the screen font without '?'");
        }

        m.reset();

        std::filesystem::remove(hddPath);
    }

}


namespace
{

    // ---------------- x86-64: вход в long mode из реального режима и 64-битный код ----------------
    void TestLongMode()
    {
        PcConfig cfg;

        cfg.ramMb = 64;
        cfg.postDelayMs = 0;

        auto m = std::make_unique<PcMachine>(cfg);

        m->PowerOn();

        // таблицы страниц: PML4 70000h, PDPT 71000h, PD 72000h (2 МБ страницы 0..4 МБ),
        // PML4[511] -> PDPT 73000h, PDPT[510] -> тот же PD: FFFFFFFF80000000h = физический 0
        std::memset(m->ram + 0x70000, 0, 0x4000);

        auto put64 = [&](uint32_t at, uint64_t v) { std::memcpy(m->ram + at, &v, 8); };

        put64(0x70000, 0x71003);
        put64(0x70000 + 511 * 8, 0x73003);
        put64(0x71000, 0x72003);
        put64(0x73000 + 510 * 8, 0x72003);
        put64(0x72000, 0x000083);
        put64(0x72008, 0x200083);

        X86Emitter e(0x7C00);

        e.Byte(0xFA);
        e.Bytes({ 0x0F, 0x01, 0x16 }); e.Abs16("gdtr");                  // lgdt
        e.Bytes({ 0x66, 0x0F, 0x20, 0xE0, 0x66, 0x83, 0xC8, 0x20, 0x66, 0x0F, 0x22, 0xE0 });   // CR4.PAE
        e.Bytes({ 0x66, 0xB8, 0x00, 0x00, 0x07, 0x00, 0x66, 0x0F, 0x22, 0xD8 });               // CR3 = 70000h
        e.Bytes({ 0x66, 0xB9, 0x80, 0x00, 0x00, 0xC0, 0x0F, 0x32 });                           // rdmsr EFER
        e.Bytes({ 0x66, 0x0D, 0x01, 0x01, 0x00, 0x00, 0x0F, 0x30 });                           // LME + SCE
        e.Bytes({ 0x66, 0x0F, 0x20, 0xC0, 0x66, 0x0D, 0x01, 0x00, 0x00, 0x80, 0x66, 0x0F, 0x22, 0xC0 });   // PE + PG
        e.Byte(0xEA); e.Abs16("long"); e.Word(0x08);                      // far jmp 08:long

        e.Label("long");
        e.Bytes({ 0x66, 0xB8, 0x10, 0x00, 0x8E, 0xD8, 0x8E, 0xC0, 0x8E, 0xD0 });               // ds, es, ss = 10h
        e.Bytes({ 0x48, 0xBC }); e.Dword(0x90000); e.Dword(0);                               // mov rsp, 90000h
        e.Bytes({ 0x48, 0xB8 }); e.Dword(0x9ABCDEF0); e.Dword(0x12345678);                   // mov rax, imm64
        e.Bytes({ 0x48, 0x89, 0xC3 });                                                       // mov rbx, rax
        e.Bytes({ 0x48, 0xC1, 0xEB, 0x20 });                                                 // shr rbx, 32
        e.Bytes({ 0x49, 0xC7, 0xC0, 0x05, 0x00, 0x00, 0x00 });                               // mov r8, 5
        e.Bytes({ 0x4E, 0x8D, 0x0C, 0x45, 0x01, 0x00, 0x00, 0x00 });                         // lea r9, [r8*2+1]
        e.Bytes({ 0x50, 0x59, 0x49, 0x89, 0xCC });                                           // push rax; pop rcx; mov r12, rcx
        e.Bytes({ 0x48, 0xC7, 0xC0 }); e.Abs32("func");                                      // mov rax, func
        e.Bytes({ 0xFF, 0xD0 });                                                             // call rax
        e.Bytes({ 0x4C, 0x8B, 0x15 }); e.Rel32("data");                                      // mov r10, [rip+data]
        e.Bytes({ 0x48, 0xB8 }); e.Dword(0xD4A51000); e.Dword(0x000000E8);                   // rax = 1 000 000 000 000
        e.Bytes({ 0x31, 0xD2 });                                                             // xor edx, edx
        e.Bytes({ 0x49, 0xC7, 0xC3, 0x07, 0x00, 0x00, 0x00 });                               // mov r11, 7
        e.Bytes({ 0x49, 0xF7, 0xF3, 0x49, 0x89, 0xD5 });                                     // div r11; mov r13, rdx
        e.Bytes({ 0x48, 0xA3 }); e.Dword(0x5000); e.Dword(0);                                // mov [5000h], rax
        e.Bytes({ 0x48, 0xBE }); e.Dword(0x80005000); e.Dword(0xFFFFFFFF);                   // mov rsi, FFFFFFFF80005000h
        e.Bytes({ 0x48, 0x8B, 0x3E });                                                       // mov rdi, [rsi]
        // SYSCALL: LSTAR = handler, STAR: CS 08h
        e.Bytes({ 0xB9, 0x82, 0x00, 0x00, 0xC0, 0xB8 }); e.Abs32("handler"); e.Bytes({ 0x31, 0xD2, 0x0F, 0x30 });
        e.Bytes({ 0xB9, 0x81, 0x00, 0x00, 0xC0, 0x31, 0xC0, 0xBA, 0x08, 0x00, 0x00, 0x00, 0x0F, 0x30 });
        e.Bytes({ 0x0F, 0x05 });                                                             // syscall
        e.Label("after");
        e.Byte(0xF4);

        e.Label("handler");
        e.Bytes({ 0x48, 0x89, 0x0C, 0x25, 0x08, 0x50, 0x00, 0x00 });                         // mov [5008h], rcx
        e.Bytes({ 0xC6, 0x04, 0x25, 0xF0, 0x04, 0x00, 0x00, 0x01 });                         // mov byte [4F0h], 1
        e.Byte(0xF4);

        e.Label("func");
        e.Bytes({ 0x48, 0xC7, 0xC2, 0x2A, 0x00, 0x00, 0x00, 0xC3 });                         // mov rdx, 42; ret

        e.Align(8);
        e.Label("data");
        e.Dword(0x55667788); e.Dword(0x11223344);

        e.Align(8);
        e.Label("gdt");
        e.Bytes({ 0, 0, 0, 0, 0, 0, 0, 0 });
        e.Bytes({ 0xFF, 0xFF, 0, 0, 0, 0x9A, 0xAF, 0 });         // 08: код 64 бита
        e.Bytes({ 0xFF, 0xFF, 0, 0, 0, 0x92, 0xCF, 0 });         // 10: данные
        e.Label("gdtr");
        e.Word(3 * 8 - 1);
        e.Abs32("gdt");
        e.Finish();

        LoadReal(*m, e);
        RunSteps(*m);

        PcCpu& c = m->cpu;

        uint64_t quotient = 0, ret = 0;

        std::memcpy(&quotient, m->ram + 0x5000, 8);
        std::memcpy(&ret, m->ram + 0x5008, 8);

        bool entered = c.LongMode() && c.Mode64() && c.seg[PcCpu::CS].sel == 0x08;

        Check(entered, "x64: real mode -> long mode (PAE, EFER.LME, CR0.PG, far jump to 64-bit code)"); if (!entered) Dump(*m);

        Check(c.g[PcCpu::EBX] == 0x12345678 && c.g[9] == 11 && c.g[12] == 0x123456789ABCDEF0ull,
            "x64: 64-bit registers, REX, R8-R15, LEA with SIB, PUSH/POP");

        Check(c.g[10] == 0x1122334455667788ull, "x64: RIP-relative addressing");

        Check(quotient == 142857142857ull && c.g[13] == 1 && c.g[PcCpu::EDI] == quotient,
            "x64: 64-bit DIV, moffs64 store, 4-level paging with a high (kernel) address");

        Check(m->ram[0x4F0] == 1 && ret == 0x7C00 + e.Address("after") - 0x7C00,
            "x64: SYSCALL to LSTAR with return address in RCX");
    }

}


namespace
{

    // ---------------- x86-64: IDT, IRETQ, #PF, SSE с REX, строки, кольцо 3 ----------------
    void TestLongMode2()
    {
        PcConfig cfg;

        cfg.ramMb = 64;
        cfg.postDelayMs = 0;

        auto m = std::make_unique<PcMachine>(cfg);

        m->PowerOn();

        std::memset(m->ram + 0x70000, 0, 0x4000);

        auto put64 = [&](uint32_t at, uint64_t v) { std::memcpy(m->ram + at, &v, 8); };

        // как в первом тесте, но страницы доступны кольцу 3 (бит U)
        put64(0x70000, 0x71007);
        put64(0x71000, 0x72007);
        put64(0x72000, 0x000087);
        put64(0x72008, 0x200087);

        X86Emitter e(0x7C00);

        e.Byte(0xFA);
        e.Bytes({ 0x0F, 0x01, 0x16 }); e.Abs16("gdtr");
        e.Bytes({ 0x66, 0x0F, 0x20, 0xE0, 0x66, 0x0D, 0x20, 0x02, 0x00, 0x00, 0x66, 0x0F, 0x22, 0xE0 });   // PAE + OSFXSR
        e.Bytes({ 0x66, 0xB8, 0x00, 0x00, 0x07, 0x00, 0x66, 0x0F, 0x22, 0xD8 });
        e.Bytes({ 0x66, 0xB9, 0x80, 0x00, 0x00, 0xC0, 0x0F, 0x32, 0x66, 0x0D, 0x01, 0x01, 0x00, 0x00, 0x0F, 0x30 });
        e.Bytes({ 0x66, 0x0F, 0x20, 0xC0, 0x66, 0x0D, 0x01, 0x00, 0x00, 0x80, 0x66, 0x0F, 0x22, 0xC0 });
        e.Byte(0xEA); e.Abs16("long"); e.Word(0x08);

        e.Label("long");
        e.Bytes({ 0x66, 0xB8, 0x10, 0x00, 0x8E, 0xD8, 0x8E, 0xC0, 0x8E, 0xD0 });
        e.Bytes({ 0x48, 0xBC }); e.Dword(0x90000); e.Dword(0);
        e.Bytes({ 0x0F, 0x01, 0x1C, 0x25 }); e.Abs32("idtr");                                // lidt [idtr]
        e.Bytes({ 0xB8, 0x28, 0x00, 0x00, 0x00, 0x0F, 0x00, 0xD8 });                         // ltr 28h

        // INT 40h -> обработчик, IRETQ назад
        e.Bytes({ 0xCD, 0x40 });

        // #PF по адресу 0000 1234 5678 9000 (не отображён): обработчик пропустит инструкцию
        e.Bytes({ 0x48, 0xB8 }); e.Dword(0x56789000); e.Dword(0x00001234);
        e.Bytes({ 0x8A, 0x18 });                                                             // mov bl, [rax]
        e.Label("afterpf");

        // SSE: xmm9 = [data16], paddd xmm9, xmm9, movq r14, xmm9
        e.Bytes({ 0x66, 0x44, 0x0F, 0x6F, 0x0C, 0x25 }); e.Abs32("data16");                  // movdqa xmm9, [data16]
        e.Bytes({ 0x66, 0x45, 0x0F, 0xFE, 0xC9 });                                           // paddd xmm9, xmm9
        e.Bytes({ 0x66, 0x4D, 0x0F, 0x7E, 0xCE });                                           // movq r14, xmm9

        // REP MOVSB: 8 байт data16 -> 6000h
        e.Bytes({ 0x48, 0xBE }); e.Abs32("data16"); e.Dword(0);
        e.Bytes({ 0x48, 0xBF, 0x00, 0x60, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 });
        e.Bytes({ 0x48, 0xC7, 0xC1, 0x08, 0x00, 0x00, 0x00, 0xF3, 0xA4 });

        // SYSRET в кольцо 3, оттуда SYSCALL обратно
        e.Bytes({ 0xB9, 0x82, 0x00, 0x00, 0xC0, 0xB8 }); e.Abs32("kernel"); e.Bytes({ 0x31, 0xD2, 0x0F, 0x30 });
        e.Bytes({ 0xB9, 0x81, 0x00, 0x00, 0xC0, 0x31, 0xC0, 0xBA, 0x08, 0x00, 0x28, 0x00, 0x0F, 0x30 });    // STAR: SYSCALL 08h, SYSRET база 28h (CS 3Bh, SS 33h)
        e.Bytes({ 0x48, 0xC7, 0xC1 }); e.Abs32("user");                                    // rcx = user
        e.Bytes({ 0x49, 0xC7, 0xC3, 0x02, 0x00, 0x00, 0x00 });                               // r11 = флаги
        e.Bytes({ 0x48, 0x0F, 0x07 });                                                       // sysretq

        e.Label("user");
        e.Bytes({ 0x8C, 0xC8 });                                                             // mov eax, cs
        e.Bytes({ 0x49, 0x89, 0xC7 });                                                       // mov r15, rax
        e.Bytes({ 0x0F, 0x05 });                                                             // syscall

        e.Label("kernel");
        e.Bytes({ 0xC6, 0x04, 0x25, 0xF0, 0x04, 0x00, 0x00, 0x01, 0xF4 });                   // метка, hlt

        e.Label("int40");
        e.Bytes({ 0x49, 0xC7, 0xC4, 0x40, 0x00, 0x00, 0x00, 0x48, 0xCF });                   // mov r12, 40h; iretq

        e.Label("pf");
        e.Bytes({ 0x41, 0x0F, 0x20, 0xD5 });                                                 // mov r13, cr2
        e.Bytes({ 0x48, 0x83, 0xC4, 0x08 });                                                 // add rsp, 8 (код ошибки)
        e.Bytes({ 0x48, 0xC7, 0x04, 0x24 }); e.Abs32("afterpf");                             // [rsp] = afterpf
        e.Bytes({ 0x48, 0xCF });                                                             // iretq

        e.Align(16);
        e.Label("data16");
        e.Dword(1); e.Dword(2); e.Dword(3); e.Dword(4);

        e.Align(8);
        e.Label("gdt");
        e.Bytes({ 0, 0, 0, 0, 0, 0, 0, 0 });
        e.Bytes({ 0xFF, 0xFF, 0, 0, 0, 0x9A, 0xAF, 0 });         // 08 код 64
        e.Bytes({ 0xFF, 0xFF, 0, 0, 0, 0x92, 0xCF, 0 });         // 10 данные
        e.Bytes({ 0xFF, 0xFF, 0, 0, 0, 0xFA, 0xCF, 0 });         // 18 код 32, кольцо 3 (SYSRET: +8 SS, +16 CS64)
        e.Bytes({ 0xFF, 0xFF, 0, 0, 0, 0xF2, 0xCF, 0 });         // 20 данные, кольцо 3
        e.Bytes({ 0x67, 0x00 }); e.Abs16("tss"); e.Bytes({ 0x00, 0x89, 0x00, 0x00 });     // 28 TSS (16 байт)
        e.Bytes({ 0, 0, 0, 0, 0, 0, 0, 0 });
        e.Bytes({ 0xFF, 0xFF, 0, 0, 0, 0xFA, 0xAF, 0 });         // 38 код 64, кольцо 3
        e.Label("gdtr");
        e.Word(8 * 8 - 1);
        e.Abs32("gdt");

        e.Align(8);
        e.Label("tss");
        e.Dword(0); e.Dword(0x8F000); e.Dword(0);                                            // RSP0
        e.Fill(e.Address("tss") + 0x68);

        e.Align(16);
        e.Label("idt");

        for (int i = 0; i < 0x41; i++)
        {
            const char* h = i == 14 ? "pf" : "int40";

            e.Abs16(h);                 // смещение 15:0
            e.Word(0x08);
            e.Word(0x8E00);             // шлюз прерывания, DPL 0
            e.Word(0);                  // смещение 31:16
            e.Dword(0);                 // смещение 63:32
            e.Dword(0);
        }

        e.Label("idtr");
        e.Word(0x41 * 16 - 1);
        e.Abs32("idt"); e.Dword(0);
        e.Finish();

        LoadReal(*m, e);
        RunSteps(*m);

        PcCpu& c = m->cpu;

        uint8_t copied[8];

        std::memcpy(copied, m->ram + 0x6000, 8);

        Check(c.g[12] == 0x40, "x64: INT through a 16-byte IDT gate and IRETQ");
        Check(c.g[13] == 0x0000123456789000ull, "x64: page fault above 4 GB, CR2 holds the 64-bit address");
        Check(c.g[14] == ((uint64_t)4 << 32 | 2), "x64: SSE with REX (XMM9) and MOVQ r64, xmm");
        Check(copied[0] == 1 && copied[4] == 2, "x64: REP MOVSB with 64-bit RSI/RDI/RCX");
        Check((c.g[15] & 0xFFFF) == 0x3B && m->ram[0x4F0] == 1 && c.cpl == 0, "x64: SYSRET to ring 3 and SYSCALL back to ring 0");
    }

}


int RunDdiCacheBenchmark()
{
    const auto file = std::filesystem::temp_directory_path() /
        ("dimobox-ddi-bench-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".ddi");
    std::vector<uint8_t> data(32u * 1024 * 1024), back(4096);
    for (size_t i = 0; i < data.size(); i++) data[i] = (uint8_t)((i * 13) ^ (i >> 9) ^ (i >> 17));
    bool ok = CreateDdiDisk(file.string(), 64);
    {
        PcDisk d;
        ok = ok && d.Open(file.string(), false) && d.Write(0, (uint32_t)(data.size() / 512), data.data());
    }
    double ms = 0, sequentialMs = 0;
    {
        PcDisk d;
        ok = ok && d.Open(file.string(), false);
        uint32_t random = 0x12345678;
        const auto start = std::chrono::steady_clock::now();
        for (int i = 0; i < 4096 && ok; i++)
        {
            random ^= random << 13; random ^= random >> 17; random ^= random << 5;
            const uint32_t at = (random % (data.size() / 4096)) * 4096;
            ok = d.Read(at / 512, 8, back.data()) && std::memcmp(back.data(), data.data() + at, back.size()) == 0;
        }
        ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        back.resize(128 * 1024);
        const auto sequentialStart = std::chrono::steady_clock::now();
        for (size_t at = 0; at < data.size() && ok; at += back.size())
        {
            ok = d.Read(at / 512, (uint32_t)(back.size() / 512), back.data()) &&
                std::memcmp(back.data(), data.data() + at, back.size()) == 0;
        }
        sequentialMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - sequentialStart).count();
    }
    std::filesystem::remove(file);
    std::printf("DDI cache: %s, 4096 scattered 4KiB reads in %.2f ms\n", ok ? "PASS" : "FAIL", ms);
    std::printf("DDI cache: sequential 32MiB read in %.2f ms\n", sequentialMs);
    PcDisk::PrintIoStats();
    return ok ? 0 : 1;
}


int RunHyperMmioTests()
{
    std::string why;
    if (!PcHyper::Available(&why))
    {
        std::printf("WHPX unavailable: %s\n", why.c_str());
        return 77;
    }

    PcHyper::forceOff = false;
    auto m = NewMachine();
    if (!m->hv)
    {
        std::printf("WHPX startup failed: %s\n", m->hyperStatus.c_str());
        return 1;
    }

    // Первые 2 МиБ — RAM, следующие 2 МиБ — псевдоним IOAPIC: проверяем именно MMIO, не память.
    std::memset(m->ram + 0x70000, 0, 0x3000);
    auto put64 = [&](uint32_t at, uint64_t v) { std::memcpy(m->ram + at, &v, 8); };
    put64(0x70000, 0x71003);
    put64(0x71000, 0x72003);
    put64(0x72000, 0x83);
    put64(0x72008, 0xFEC00083);
    put64(0x72010, 0xFEE00083);

    X86Emitter e(0x7C00);
    e.Byte(0xFA);
    e.Bytes({ 0x0F, 0x01, 0x16 }); e.Abs16("gdtr");
    e.Bytes({ 0x66, 0x0F, 0x20, 0xE0, 0x66, 0x83, 0xC8, 0x20, 0x66, 0x0F, 0x22, 0xE0 });
    e.Bytes({ 0x66, 0xB8, 0x00, 0x00, 0x07, 0x00, 0x66, 0x0F, 0x22, 0xD8 });
    e.Bytes({ 0x66, 0xB9, 0x80, 0x00, 0x00, 0xC0, 0x0F, 0x32 });
    e.Bytes({ 0x66, 0x0D, 0x00, 0x01, 0x00, 0x00, 0x0F, 0x30 });
    e.Bytes({ 0x66, 0x0F, 0x20, 0xC0, 0x66, 0x0D, 0x01, 0x00, 0x00, 0x80, 0x66, 0x0F, 0x22, 0xC0 });
    e.Byte(0xEA); e.Abs16("long"); e.Word(8);
    e.Label("long");
    e.Bytes({ 0x66, 0xB8, 0x10, 0, 0x8E, 0xD8, 0x8E, 0xC0, 0x8E, 0xD0 });
    e.Bytes({ 0x41, 0xB8 }); e.Dword(0x200000);                       // r8d = IOAPIC
    e.Bytes({ 0x41, 0xC7, 0x00 }); e.Dword(0);                       // [r8] = индекс ID
    e.Bytes({ 0x41, 0xB9 }); e.Dword(0x03000000);
    e.Bytes({ 0x45, 0x89, 0x48, 0x10 });                            // [r8+10h] = r9d
    e.Bytes({ 0x49, 0xC7, 0xC1, 0xFF, 0xFF, 0xFF, 0xFF });          // r9 = -1
    e.Bytes({ 0x45, 0x8B, 0x48, 0x10 });                            // r9d = [r8+10h], старшие 32 бита -> 0
    e.Bytes({ 0x4C, 0x89, 0x0C, 0x25 }); e.Dword(0x5000);
    e.Byte(0xB8); e.Dword(1);
    e.Byte(0xA3); e.Dword(0x200000); e.Dword(0);                     // moffs64: индекс версии
    e.Byte(0xA1); e.Dword(0x200010); e.Dword(0);                     // EAX = версия
    e.Byte(0xA3); e.Dword(0x5008); e.Dword(0);
    e.Bytes({ 0x44, 0x8B, 0x14, 0x25 }); e.Dword(0x200010);          // r10d = версия, SIB+disp32
    e.Bytes({ 0x4C, 0x89, 0x14, 0x25 }); e.Dword(0x5010);
    // REX.W остаётся на общем обработчике, соседнее слово IOAPIC возвращает 0.
    e.Bytes({ 0x49, 0x8B, 0x40, 0x10 });
    e.Bytes({ 0x48, 0x89, 0x04, 0x25 }); e.Dword(0x5018);
    // TPR синхронизируется с CR8 до и после быстрого MMIO, как и в общем обработчике.
    e.Bytes({ 0x41, 0xB8 }); e.Dword(0x400000);
    e.Bytes({ 0x41, 0xC7, 0x80 }); e.Dword(0x80); e.Dword(0x50);
    e.Bytes({ 0x44, 0x0F, 0x20, 0xC0 });                             // rax = CR8
    e.Bytes({ 0x48, 0x89, 0x04, 0x25 }); e.Dword(0x5020);
    e.Bytes({ 0x41, 0x8B, 0x80 }); e.Dword(0x80);
    e.Byte(0xA3); e.Dword(0x5028); e.Dword(0);
    e.Bytes({ 0x41, 0xC7, 0x80 }); e.Dword(0x80); e.Dword(0);
    e.Bytes({ 0x41, 0xB8 }); e.Dword(0x200000);
    e.Byte(0xB9); e.Dword(20000);
    e.Label("mmio_loop");
    e.Bytes({ 0x41, 0x8B, 0x40, 0x10 });
    e.Bytes({ 0x83, 0xE9, 1, 0x0F, 0x85 }); e.Rel32("mmio_loop");
    e.Bytes({ 0xC6, 0x04, 0x25 }); e.Dword(Mark); e.Byte(1);
    e.Byte(0xF4);
    e.Align(8);
    e.Label("gdt");
    e.Bytes({ 0, 0, 0, 0, 0, 0, 0, 0 });
    e.Bytes({ 0xFF, 0xFF, 0, 0, 0, 0x9A, 0xAF, 0 });
    e.Bytes({ 0xFF, 0xFF, 0, 0, 0, 0x92, 0xCF, 0 });
    e.Label("gdtr"); e.Word(23); e.Abs32("gdt"); e.Finish();
    LoadReal(*m, e);
    const auto started = std::chrono::steady_clock::now();
    bool reached = RunUntilMark(*m, 5000);
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
    uint64_t result[6] = {};
    std::memcpy(result, m->ram + 0x5000, sizeof(result));
    bool ok = reached && m->hv && !m->hv->failed && result[0] == 0x03000000 &&
        result[1] == 0x00170011 && result[2] == 0x00170011 && result[3] == 0x00170011 && result[4] == 5 && result[5] == 0x50;
    std::printf("WHPX x64 MMIO: %s, ID=%llX version=%llX SIB=%llX fast=%llu\n", ok ? "PASS" : "FAIL",
        (unsigned long long)result[0], (unsigned long long)result[1], (unsigned long long)result[2],
        m->hv ? (unsigned long long)m->hv->fastMmio : 0);
    std::printf("WHPX MMIO: CR8=%llu TPR=%llX, 20000 reads in %.2f ms\n",
        (unsigned long long)result[4], (unsigned long long)result[5], ms);
    return ok ? 0 : 1;
}


extern bool PcPppSelfTest();

static void TestDialup()
{
    Check(PcPppSelfTest(), "PPP: negotiation, framing, authentication and bidirectional IPv4");
    PcConfig cfg;
    cfg.ramMb = 16;
    cfg.postDelayMs = 0;
    cfg.isaOnly = true;
    cfg.modem = true;
    cfg.network = true;
    auto m = std::make_unique<PcMachine>(cfg);
    m->PowerOn();
    auto read = [&](int reg) { return m->IoRead(0x2F8 + reg, 1); };
    auto write = [&](int reg, int value) { m->IoWrite(0x2F8 + reg, value, 1); };
    auto send = [&](const char* command) { while (*command) write(0, *command++); };
    auto receive = [&]() {
        std::string text;
        while ((read(5) & 1) && text.size() < 4096) text += (char)read(0);
        return text;
    };
    Check(m->ram[0x402] == 0xF8 && m->ram[0x403] == 2 &&
          (m->ram[0x411] & 14) == 4 && !m->pci.network,
          "COM2: BIOS reports second UART, no duplicate NAT NIC");
    write(3, 0x80);
    write(0, 3);
    write(1, 0);
    Check(read(0) == 3 && read(1) == 0, "COM2: divisor latch");
    write(3, 3);
    write(4, 0x1F);
    write(0, 0xA5);
    Check((read(6) & 0xF0) == 0xF0 && read(0) == 0xA5 && (read(5) & 1) == 0,
          "COM2: diagnostic loopback and line status");
    write(4, 11); write(2, 7); write(1, 1);
    send("ate0v1q0&d2&c1s0=0\r");
    Check(read(2) == 0xC4 && receive().find("\r\nOK\r\n") != std::string::npos && read(2) == 0xC1,
          "COM2: 16550A receive interrupt and Hayes initialization");
    send("ATQ0V0\r");
    Check(receive() == "0\r", "COM2: numeric Hayes result");
    send("ATV1\r");
    receive();
    send("ATDT1234\r");
    Check(receive() == "\r\nNO CARRIER\r\n" && !(read(6) & 128),
          "COM2: only local virtual number 555 can connect");
    send("ATDT555\r");
    auto reply = receive();
    Check(reply.find("\r\nCONNECT\r\n\x7E") == 0 && (read(6) & 128) && m->SerialLog().empty(),
          "COM2: carrier then LCP, isolated from COM1 log");
    // A real serial byte stream. Negotiate the link, then ping the internal
    // gateway through both PPP directions and NAT, with no external traffic.
    auto frame = [&](std::vector<uint8_t> bytes) {
        uint16_t crc = 0xFFFF;
        for (auto v : bytes)
        {
            crc ^= v;
            for (int bit = 0; bit < 8; ++bit) crc = (crc >> 1) ^ ((crc & 1) ? 0x8408 : 0);
        }
        bytes.push_back(uint8_t(~crc));
        bytes.push_back(uint8_t((~crc) >> 8));
        write(0, 0x7E);
        for (auto v : bytes)
        {
            if (v < 32 || v == 0x7D || v == 0x7E) { write(0, 0x7D); v ^= 0x20; }
            write(0, v);
        }
        write(0, 0x7E);
    };
    frame({255,3,192,33,2,1,0,10,2,6,0,0,0,0}); // LCP ack
    frame({255,3,192,33,1,9,0,4});
    receive();
    frame({255,3,128,33,2,2,0,10,3,6,10,0,2,2}); // IPCP ack
    frame({255,3,128,33,1,10,0,16,3,6,10,0,2,15,129,6,10,0,2,3});
    receive();
    frame({255,3,0,33,0x45,0,0,28,0,0,0,0,64,1,0x62,0xD1,10,0,2,15,10,0,2,2,
           8,0,0xE5,0xCA,0x12,0x34,0,1});
    m->modem->Update();
    std::vector<uint8_t> echo;
    bool escaped = false;
    for (uint8_t v : receive())
    {
        if (escaped) { echo.push_back(v ^ 32); escaped = false; }
        else if (v == 0x7D) escaped = true;
        else if (v != 0x7E) echo.push_back(v);
    }
    Check(echo.size() == 34 && echo[2] == 0 && echo[3] == 0x21 && echo[13] == 1 &&
          echo[19] == 2 && echo[23] == 15 && echo[24] == 0 && echo[28] == 0x12 && echo[29] == 0x34,
          "COM2: serial LCP and IPCP followed by NAT gateway ICMP echo");
    write(4, 10);
    Check(!(read(6) & 128) && receive() == "\r\nNO CARRIER\r\n", "COM2: DTR closes PPP");
    cfg.network = false;
    m = std::make_unique<PcMachine>(cfg);
    m->PowerOn();
    send("ATDP555\r");
    Check(receive().find("NO CARRIER") != std::string::npos, "COM2: network disabled");
}

static void TestLegacyMachine()
{
    PcConfig cfg;
    cfg.ramMb = 16; cfg.isaOnly = true; cfg.scsi = true; cfg.postDelayMs = 0;
    auto m = std::make_unique<PcMachine>(cfg);
    m->PowerOn();
    m->IoWrite(0xCF8, 0x80000000, 4);
    Check(m->IoRead(0xCFC, 4) == 0xFFFFFFFF && !m->pci.enabled && m->bmBase == 0,
        "ISA machine: PCI enumeration and bus master disabled");
    Check(!m->config.acpi && !m->config.usb && !m->config.hda && !m->config.ac97 && m->net.model == 0,
        "ISA machine: legacy devices selected");
    m->IoWrite(0x226, 1, 1); m->IoWrite(0x226, 0, 1);
    Check(m->IoRead(0x22A, 1) == 0xAA, "ISA SB16 DSP reset reply");
    m->IoWrite(0x331, 0x0B, 1);
    Check(m->IoRead(0x331, 1) == 0x40 && m->IoRead(0x331, 1) == 4 && m->IoRead(0x331, 1) == 7,
        "ISA SCSI routed to ports: DMA6 / IRQ11 / ID7");

    auto mixer = [&](uint8_t index, uint8_t value)
    {
        m->IoWrite(0x224, index, 1);
        m->IoWrite(0x225, value, 1);
        return m->IoRead(0x225, 1);
    };
    Check(mixer(0x81, 0x42) == 0x22 && mixer(0x81, 0x88) == 0x88 &&
        mixer(0x80, 4) == 4, "ISA SB16: DMA6 reserved for AHA, allow DMA3/7 and IRQ7");
    mixer(0, 0);
    m->pic.Write(0x21, 0x7F); // разрешён только IRQ7
    m->IoWrite(0x22C, 0xF3, 1);
    m->IoWrite(0x224, 0x82, 1);
    Check(m->IrqPending() && m->AcknowledgeIrq() == 0x0F && m->IoRead(0x225, 1) == 2,
        "ISA SB16: mixer reset preserves selected IRQ");
    m->IoWrite(0x22C, 0x10, 1); m->IoWrite(0x22C, 0xFF, 1);
    m->IoWrite(0x226, 1, 1); m->IoWrite(0x226, 0, 1);
    short silence[4] = {};
    m->sb16.Mix(silence, 4, 44100);
    Check(m->IoRead(0x225, 1) == 0 && !silence[0], "ISA SB16: DSP reset discards pending IRQ and queued PCM");

    // Exercise both DMA controllers through the same guest ports as an ISA
    // driver. Check the actual mixer output, including the end of the block.
    mixer(0x81, 0x22);
    for (bool wide : {false, true})
    {
        auto write = [&](int port, int value) { m->IoWrite((uint16_t)port, (uint8_t)value, 1); };
        write(wide ? 0xD8 : 0x0C, 0);
        write(wide ? 0x8B : 0x83, 2);
        write(wide ? 0xC4 : 2, 0); write(wide ? 0xC4 : 2, 0);
        write(wide ? 0xC6 : 3, 3); write(wide ? 0xC6 : 3, 0);
        write(wide ? 0xD6 : 0x0B, 0x49);
        write(wide ? 0xD4 : 0x0A, 1);
        const uint8_t sample8[] = {192, 64, 128, 224};
        const int16_t sample16[] = {16384, -16384, 0, 24576};
        if (wide) std::memcpy(m->ram + 0x20000, sample16, sizeof(sample16));
        else std::memcpy(m->ram + 0x20000, sample8, sizeof(sample8));
        write(0x22C, 0x41); write(0x22C, 0xAC); write(0x22C, 0x44);
        write(0x22C, wide ? 0xB0 : 0xC0); write(0x22C, wide ? 0x10 : 0);
        write(0x22C, 3); write(0x22C, 0);
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        m->sb16.Update();
        short audio[1025] = {};
        m->sb16.Mix(audio, wide ? 1025 : 8, 44100);
        write(0x224, 0x82);
        Check(audio[0] > 10000 && audio[1] == -audio[0] && audio[2] == 0 && audio[3] > audio[0] &&
            audio[4] == 0 && audio[1024] == 0 && m->IoRead(0x225, 1) == (wide ? 2u : 1u),
            wide ? "ISA SB16: signed PCM via DMA5 and IRQ" : "ISA SB16: unsigned PCM via DMA1 and IRQ");
        m->IoRead(wide ? 0x22F : 0x22E, 1);
    }

    VmConfig saved, restored;
    saved.isaOnly = true; saved.scsi = true; saved.scsiImages[6] = "disk6.img"; saved.scsiCd[3] = true;
    std::string file = TempFile("dimobox_legacy_vm.cfg");
    Check(saved.Save(file) && VmConfig::Load(file, restored) && restored.isaOnly && restored.scsi &&
        restored.scsiImages[6] == "disk6.img" && restored.scsiCd[3], "legacy VM configuration roundtrip");
    std::remove(file.c_str());
}


// IDE и ATAPI на одном шлейфе, как в ВМ с общей папкой и ISO.
static void TestLegacyStorage()
{
    namespace fs = std::filesystem;
    auto dir = fs::temp_directory_path() / ("dimobox_legacy_" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    if (!fs::create_directory(dir))
    {
        Check(false, "legacy storage: cannot create test directory");
        return;
    }

    PcConfig cfg;
    cfg.ramMb = 16;
    cfg.vramMb = 4;
    cfg.isaOnly = cfg.scsi = true;
    cfg.postDelayMs = 0;
    cfg.win9xLogoFix = false;
    cfg.network = false;
    cfg.sharedFolder = (dir / "shared").string();
    cfg.sharedImage = (dir / "shared.vfat").string();
    cfg.cdrom = (dir / "cd.iso").string();
    cfg.hdd = (dir / "system.img").string();
    fs::create_directory(dir / "shared");
    std::ofstream(dir / "shared" / "sample.txt") << "test";
    WriteFile(cfg.cdrom, std::vector<uint8_t>(32 * 2048, 0x63));
    WriteFile(cfg.hdd, std::vector<uint8_t>(1024 * 1024, 0));
    for (int i = 0; i < 7; ++i)
    {
        cfg.scsiImages[i] = (dir / ("scsi" + std::to_string(i) + ".img")).string();
        WriteFile(cfg.scsiImages[i], std::vector<uint8_t>(1024 * 1024, uint8_t(0xA0 + i)));
    }
    auto m = std::make_unique<PcMachine>(cfg);
    m->AttachShared();
    m->PowerOn();
    auto out = [&](uint16_t port, uint8_t v) { m->IoWrite(port, v, 1); };
    auto in = [&](uint16_t port) { return m->IoRead(port, 1); };
    auto snapshot = (dir / "snapshot").string();
    std::string error;
    out(0x1F6, 0xB0);
    out(0x176, 0xB0);
    Check(m->sharedOnPrimary && in(0x1F7) == 0x50 && in(0x177) == 0,
        "Win98: shared HDD on primary IDE slave, CD alone on secondary");
    bool primarySaved = m->SaveState(snapshot, error, false);
    m->ConnectShared(false);
    Check(primarySaved && m->LoadState(snapshot, error) && m->sharedOnPrimary &&
        in(0x1F7) == 0x50 && in(0x177) == 0, "snapshot: restore primary shared disk");

    // Старая схема с обоими устройствами на вторичном шлейфе (USB, AHCI, старые снимки).
    m->ConnectShared(false);
    out(0x376, 6); out(0x376, 2);
    out(0x176, 0xA0);
    out(0x177, 0xEC); // отказ ATA IDENTIFY у CD
    bool signature = (in(0x177) & 1) && in(0x174) == 0x14 && in(0x175) == 0xEB;
    out(0x176, 0xB0);
    bool slave = in(0x177) == 0x50 && in(0x174) == 0 && in(0x175) == 0;
    out(0x176, 0xA0);
    Check(signature && slave && in(0x174) == 0x14 && in(0x175) == 0xEB,
        "IDE: ATAPI signature/error isolated from shared HDD after SRST");

    // Задаём LBA до выбора устройства, как это делают старые драйверы.
    out(0x172, 1); out(0x173, 0); out(0x174, 0); out(0x175, 0);
    out(0x176, 0xF0); out(0x177, 0x20);
    out(0x176, 0xA0); // нельзя переключить устройство до завершения DRQ
    bool selected = (in(0x176) & 0x10) != 0;
    uint16_t last = 0;
    for (int i = 0; i < 256; ++i) last = (uint16_t)m->IoRead(0x170, 2);
    Check(m->SharedAttached() && selected && last == 0xAA55 && in(0x177) == 0x50,
        "IDE: shared FAT partition readable behind CD master, DRQ cannot be redirected");
    out(0x176, 0xA0); out(0x174, 0); out(0x175, 8); out(0x177, 0xA0);
    for (uint16_t word : { 0x28, 0, 0, 0, 1, 0 }) m->IoWrite(0x170, word, 2);
    bool cdOk = (in(0x177) & 8) != 0;
    for (int i = 0; i < 1024; ++i) cdOk &= m->IoRead(0x170, 2) == 0x6363;
    Check(cdOk && in(0x177) == 0x50, "IDE: read ISO after shared HDD without remounting");

    // Два IDE-диска и семь SCSI. Читаем с последнего через настоящий INT 13h.
    X86Emitter e(0x7C00);
    e.Bytes({ 0xBA, 0x88, 0, 0xB4, 0x42 });
    e.Byte(0xBE); e.Abs16("dap");
    e.Bytes({ 0xCD, 0x13, 0xF4 });
    e.Label("dap");
    e.Bytes({ 0x10, 0, 16, 0, 0, 0x30, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0 });
    e.Finish();
    LoadReal(*m, e);
    uint32_t reads = m->scsiDisks[6].reads;
    RunSteps(*m);
    Check(m->ram[0x475] == 9 && !m->cpu.Flag(PcCpu::FlagCF) && m->ram[0x3000] == 0xA6 &&
        m->ram[0x4FFF] == 0xA6 && m->scsiDisks[6].reads == reads + 1,
        "INT13: drive 88h (SCSI ID6) reads sixteen sectors in one operation");

    out(0x176, 0xB0);
    out(0x177, 0xA1); // отказ у HDD, ожидаем ABRT после восстановления
    out(0x176, 0xA0);
    bool ok = m->SaveState(snapshot, error) && m->SaveState(snapshot, error);
    out(0x376, 6); out(0x376, 2);
    ok = ok && m->LoadState(snapshot, error);
    out(0x176, 0xB0);
    Check(ok && m->hdd[1].IsOpen() && (in(0x177) & 1) && in(0x171) == 4 &&
        fs::exists(dir / "snapshot" / "disk8.img") && fs::exists(dir / "shared" / "sample.txt"),
        "snapshot: repeat SCSI save, keep shared folder and restore slave status");
    if (!ok) std::printf("  legacy snapshot: %s\n", error.c_str());
    if (ok)
    {
        // Исходный v8 заканчивался перед тегом ATA2 и двумя 10-байтными наборами регистров.
        auto state = dir / "snapshot" / "state.bin";
        fs::resize_file(state, fs::file_size(state) - 24);
        m->ConnectShared(true);
        ok = m->LoadState(snapshot, error);
        out(0x176, 0xB0);
        Check(ok && !m->sharedOnPrimary && in(0x177) == 0x50, "snapshot: v8 without ATA extension uses secondary slave");
    }
    m.reset();
    std::error_code ec;
    fs::remove_all(dir, ec);
}

int RunPcTests()
{
    // тесты проверяют эмулятор; гипервизор — только если попросили (DIMOBOX_TEST_HV=1)
    {
        char* v = nullptr;
        size_t len = 0;
        _dupenv_s(&v, &len, "DIMOBOX_TEST_HV");
        PcHyper::forceOff = !(v && v[0] == '1');
        free(v);
    }

    // немецкие буквы на экране BIOS: коды CP437, а не «??»
    Lang::Override(3);
    Check(Lang::ToScreen(Lang::Tr("Main")) == "Hauptmen\x81", "lang: ToScreen(Hauptmenu) = " + Lang::ToScreen(Lang::Tr("Main")));

    for (int lang = 1; lang < 9; lang++)
    {
        Lang::Override(lang);
        std::string shown = Lang::ToScreen(Lang::Tr("Main")) + Lang::ToScreen(Lang::Tr("Exit")) + Lang::ToScreen(Lang::Tr("Hard Disk"));
        Check(shown.find('?') == std::string::npos, "lang " + std::to_string(lang) + ": BIOS words without '?': " + shown);
    }

    // тесты сверяют английские тексты экранов
    Lang::Override(0);

    Check(RunPcUsbPassthroughTests() == 0, "USB: passthrough descriptors, control and bulk transactions");
    TestDialup();
    TestLegacyMachine();
    TestLegacyStorage();
    TestRealBasics();
    TestBios();
    TestDisks();
    TestProtected();
    TestFpu();
    TestVga();
    TestStorage();
    TestCore();
    TestBoot();
    TestBootFallthrough();
    TestUsbDisk();
    TestWin9xLogoFix();
    TestSetupMouse();
    TestSharedFolder();
    TestVesaWide();
    TestLargeFramebuffer();
    TestRtl8139();
    TestSecondNic();
    TestE1000();
    TestHda();
    TestUsb();
    TestUsbTouch();
    TestIdeDma();
    TestFast32();
    TestJitSelfModifying();
    TestJitReal16();
    TestSnapshot();
    TestDiskFormats();
    TestBiosOptions();
    TestCpuP6();
    TestFoundation();
    TestAcpiApic();
    TestDevices();
    TestVirtioGpu();
    TestVmsvga();
    TestFloppyChange();
    TestDimoboxGpu();
    TestDimoboxGpu3d();
    TestLongMode();
    TestLongMode2();

    std::cout << "\nPC tests: " << passed << " passed, " << failed << " failed\n";

    return failed == 0 ? 0 : 1;
}
