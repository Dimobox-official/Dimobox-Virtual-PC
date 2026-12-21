#include "PcMachine.h"
#include "PcJitTest.h"
#include "X86Emitter.h"
#include <chrono>
#include <memory>
#include <cstdio>
#include <cstring>
    void EnterFlat(PcMachine& m)
    {
        X86Emitter e(0x7C00);
        e.Byte(0xFA);
        e.Bytes({ 0x0F, 0x01, 0x16 }); e.Abs16("gdtr");
        e.Bytes({ 0x0F, 0x20, 0xC0, 0x0C, 0x01, 0x0F, 0x22, 0xC0 });
        e.Bytes({ 0x66, 0xEA }); e.Abs32("pm"); e.Word(0x08);
        e.Label("pm");
        e.Bytes({ 0x66, 0xB8, 0x10, 0x00, 0x8E, 0xD8, 0x8E, 0xC0, 0x8E, 0xD0 });
        e.Byte(0xF4);
        e.Align(8);
        e.Label("gdt");
        e.Bytes({ 0, 0, 0, 0, 0, 0, 0, 0 });
        e.Bytes({ 0xFF, 0xFF, 0, 0, 0, 0x9A, 0xCF, 0 });
        e.Bytes({ 0xFF, 0xFF, 0, 0, 0, 0x92, 0xCF, 0 });
        e.Bytes({ 0xFF, 0xFF, 0, 0, 0, 0x9A, 0xAF, 0 });       // 18h: 64-битный код
        e.Label("gdtr");
        e.Word(4 * 8 - 1);
        e.Abs32("gdt");
        e.Finish();

        std::memcpy(m.ram + e.origin, e.code.data(), e.code.size());

        PcCpu& c = m.cpu;
        c.Reset();

        for (int s = 0; s < 6; s++)
        {
            c.LoadSegReal(s, 0);
        }

        c.r[PcCpu::ESP] = 0x7000;
        c.eip = e.origin;
        c.eflags = 2;
        c.halted = false;

        for (int i = 0; i < 1000 && !c.halted; i++)
        {
            c.Step();
        }
    }

    void EnterLong(PcMachine& m)
    {
        EnterFlat(m);

        auto put64 = [&](uint32_t a, uint64_t v) { std::memcpy(m.ram + a, &v, 8); };

        std::memset(m.ram + 0x10000, 0, 0x3000);
        put64(0x10000, 0x11000 | 3);
        put64(0x11000, 0x12000 | 3);

        for (int i = 0; i < 16; i++)
        {
            put64(0x12000 + i * 8, ((uint64_t)i << 21) | 0x83);
        }

        const uint8_t code[] = {
            0x0F, 0x20, 0xE0, 0x83, 0xC8, 0x20, 0x0F, 0x22, 0xE0,           // cr4 |= PAE
            0xB8, 0x00, 0x00, 0x01, 0x00, 0x0F, 0x22, 0xD8,                 // cr3 = 10000h
            0xB9, 0x80, 0x00, 0x00, 0xC0, 0x0F, 0x32, 0x0D, 0x00, 0x01, 0x00, 0x00, 0x0F, 0x30,     // EFER.LME
            0x0F, 0x20, 0xC0, 0x0D, 0x00, 0x00, 0x00, 0x80, 0x0F, 0x22, 0xC0,                       // cr0 |= PG
            0xEA, 0x31, 0x7E, 0x00, 0x00, 0x18, 0x00,                       // jmp 18h:7E31h
            0xF4 };                                                         // 7E31h: hlt (64 бита)

        std::memcpy(m.ram + 0x7E00, code, sizeof(code));

        PcCpu& c = m.cpu;
        c.eip = 0x7E00;
        c.halted = false;

        for (int i = 0; i < 1000 && !c.halted; i++)
        {
            c.Step();
        }
    }

extern bool gJitNoTier;
// Run with --startup against libdimobox.so from the APK. Exercise grouped
// memory accesses with both a TLB hit and a split at a 4 KiB boundary.
static int TestStartup()
{
    if (PcJitStartupTest()) return 1;
    PcConfig cfg;
    cfg.ramMb=16; cfg.postDelayMs=0; cfg.acpi=false; cfg.cpu64=true;
    cfg.hwAccel=false; cfg.jit=true; cfg.bootHle=true; cfg.cpus=1;
    auto m=std::make_unique<PcMachine>(cfg);
    m->PowerOn();
    EnterLong(*m);
    auto& c=m->cpu;
    if (!c.Mode64() || !m->BootHleActive()) return 2;
    gJitNoTier=true;
    const uint8_t moves[] = {
        0x8B,0x06, 0x8B,0x4E,4, 0x8B,0x56,8, 0x8B,0x5E,12,
        0x89,0x07, 0x89,0x4F,4, 0x89,0x57,8, 0x89,0x5F,12,
        0xF3,0x0F,0x6F,0x46,16, 0xF3,0x44,0x0F,0x6F,0x4E,32,
        0xF3,0x0F,0x7F,0x47,16, 0xF3,0x44,0x0F,0x7F,0x4F,32,
        0x0F,0x10,0x56,48, 0x0F,0x10,0x5E,64,
        0x0F,0x11,0x57,48, 0x0F,0x11,0x5F,64, 0xF4
    };
    std::memcpy(m->ram+0x20000,moves,sizeof(moves));
    c.cr0 &= ~12u;
    c.cr4 |= 0x200;
    for (unsigned off : {0u, 3u, 4032u, 4064u, 4088u, 4095u})
    {
        unsigned src=0x80000+off, dst=0xA0000+off;
        for(unsigned i=0;i<80;i++) m->ram[src+i]=uint8_t(i*29+off);
        std::memset(m->ram+dst-1,0xCD,82);
        c.FlushTlb();
        c.SetRip(0x20000); c.halted=false; c.eflags=2;
        c.g[PcCpu::ESI]=src; c.g[PcCpu::EDI]=dst;
        for(int i=0;i<4;i++) c.g[i]=~0ull;
        for(int i=0;i<64 && !c.halted;i++) c.Run(256);
        if(!c.halted || c.Rip()!=0x20000+sizeof(moves) ||
           std::memcmp(m->ram+src,m->ram+dst,80) ||
           m->ram[dst-1]!=0xCD || m->ram[dst+80]!=0xCD) return 3;
        for(int i=0;i<4;i++) if(c.g[i]>>32) return 4;
    }
    if (!c.jitInstructions) return 5;
    std::puts("ARM64 JIT grouped moves: 6 passed");
    return 0;
}

int main(int argc, char** argv)
{
    if (argc==2 && !std::strcmp(argv[1],"--startup")) return TestStartup();
    PcConfig cfg; cfg.ramMb=16; cfg.postDelayMs=0; cfg.acpi=false; cfg.cpu64=true; cfg.hwAccel=false;
    auto m=std::make_unique<PcMachine>(cfg);m->PowerOn();EnterLong(*m);
    auto& c=m->cpu;
    if (!c.Mode64()) return 1;
    gJitNoTier=true;
    for(unsigned slot=0;slot<32;slot++)
    {
        uint8_t* code=m->ram+0x20000+slot*128;
        memset(code,0x90,128);unsigned k=0;
        for(int j=0;j<10;j++)
        {
            const uint8_t ins[]={0x0F,0xB6,0xC1,0x0F,0xB7,0xD0,0x8D,0x04,0x52,0x89,0xC1};
            memcpy(code+k,ins,sizeof(ins));k+=sizeof(ins);
        }
        const uint8_t tail[]={0x3D,0,0,0,0,0x74,0,0xF4};memcpy(code+k,tail,sizeof(tail));
    }
    uint64_t checksum=0;
    const auto start=std::chrono::steady_clock::now();
    for(int round=0;round<320;round++)
    {
        c.JitFlush();
        for(unsigned slot=0;slot<32;slot++)
        {
            c.eip=0x20000+slot*128;c.ripHigh=0;c.halted=false;c.eflags=2;c.g[PcCpu::ECX]=0x12345678;
            for(int tries=0;tries<100 && !c.halted;tries++)
            {
                int n=0;if(!c.JitRun(n,1000))c.Step();
            }
            if(!c.halted)return 2;
            if(c.g[0]!=312)return 3; checksum+=c.g[0];
        }
    }
    const double ms=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start).count();
    printf("compile workload: %.2f ms checksum %llX\n",ms,(unsigned long long)checksum);
}


