#include "PcMachine.h"
#include "PcHyper.h"
#include "VmConfig.h"
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>

int RunMachineSettingsTests()
{
    PcHyper::forceOff = true;
    int failed = 0;
    auto check = [&](bool ok, const char* name) { std::printf("%s %s\n",ok?"PASS":"FAIL",name);if(!ok)failed++; };
    auto realCode = [](PcMachine& machine, std::initializer_list<uint8_t> code)
    {
        auto& cpu = machine.cpu;
        cpu.Reset();
        for(int i=0;i<6;i++)cpu.LoadSegReal(i,0);
        cpu.eip=0x7C00;cpu.r[PcCpu::ESP]=0x7000;cpu.eflags=2;cpu.halted=false;
        std::copy(code.begin(),code.end(),machine.ram+0x7C00);
    };
    for(bool enabled:{false,true})
    {
        PcConfig cfg;cfg.ramMb=16;cfg.network=false;cfg.postDelayMs=0;cfg.hwAccel=false;
        cfg.hpetEnabled=enabled;cfg.tscEnabled=enabled;cfg.cpus=4;cfg.multiThread=enabled;
        auto machine=std::make_unique<PcMachine>(cfg);
        machine->PowerOn();
        check(machine->cpuCount==(enabled?4:1),enabled?"SMP creates four processors":"multithreading off creates one processor");
        auto read32=[&](uint32_t a) {uint32_t n=0;std::memcpy(&n,machine->ram+a,4);return n;};
        auto rsdt=read32(0xE0010);bool found=false;bool checksum=false;
        if(rsdt+36<machine->ramSize && std::memcmp(machine->ram+rsdt,"RSDT",4)==0)
        {
            uint32_t length=read32(rsdt+4);unsigned sum=0;
            if(length<4096 && rsdt+length<machine->ramSize)
            {
                for(uint32_t n=0;n<length;n++)sum+=machine->ram[rsdt+n];checksum=(sum&255)==0;
                for(uint32_t n=36;n+4<=length;n+=4)
                {auto table=read32(rsdt+n);if(table+4<machine->ramSize && !std::memcmp(machine->ram+table,"HPET",4))found=true;}
            }
        }
        check(checksum && found==enabled,enabled?"HPET table and ACPI checksum":"HPET absent from ACPI table list");
        uint32_t value=0;
        check(machine->MmioRead32(PcHpet::Base,value)==enabled,enabled?"HPET MMIO available":"HPET MMIO disabled");
        realCode(*machine,{0x0F,0xA2});machine->cpu.r[PcCpu::EAX]=1;machine->cpu.Step();
        check(((machine->cpu.r[PcCpu::EDX]>>4)&1)==(enabled?1u:0u),enabled?"CPUID advertises TSC":"CPUID hides TSC");
        realCode(*machine,{0x0F,0x31});
        machine->ram[6*4]=0x00;machine->ram[6*4+1]=0x80;machine->ram[6*4+2]=machine->ram[6*4+3]=0;
        machine->ram[0x8000]=0xF4;machine->cpu.Step();
        check(machine->cpu.eip==(enabled?0x7C02u:0x8000u),enabled?"RDTSC executes":"RDTSC raises UD when disabled");
    }
    {
        PcConfig cfg;
        cfg.ramMb = 16;
        cfg.network = false;
        cfg.jit = false;
        cfg.hwAccel = false;
        cfg.fastMode = true;
        cfg.tscEnabled = false;
        auto machine = std::make_unique<PcMachine>(cfg);
        machine->PowerOn();
        check(!machine->hvOn && machine->cpu.jitEnabled == (PC_JIT_HOST != 0),
            "fast mode uses the software backend when hardware acceleration is disabled");
        check(!machine->config.bootHle, "fast mode does not enable boot HLE");
    }
    VmConfig config;config.fastMode=true;config.name="Settings test";config.hpetEnabled=false;config.tscEnabled=false;config.multiThread=false;
    config.dnsServer="1.1.1.1";config.hostForward="tcp:8080:80";
    auto file=std::filesystem::temp_directory_path()/"dimobox-settings-roundtrip.cfg";
    VmConfig loaded;
    check(!config.bootHle && !loaded.bootHle, "boot HLE defaults to off");
    check(config.Save(file.string())&&VmConfig::Load(file.string(),loaded)&&loaded.fastMode&&!loaded.hpetEnabled&&!loaded.tscEnabled&&!loaded.multiThread&&loaded.dnsServer==config.dnsServer&&loaded.hostForward==config.hostForward,"settings survive save and load");
    config.fastMode = false;
    config.bootHle = true;
    check(config.Save(file.string()) && VmConfig::Load(file.string(), loaded) &&
        loaded.bootHle && !loaded.fastMode, "boot HLE persists independently of fast mode");
    config.bootHle = false;
    check(config.Save(file.string()) && VmConfig::Load(file.string(), loaded) &&
        !loaded.bootHle, "boot HLE can be disabled again");
    loaded.bootHle = true;
    std::ofstream(file) << "name=Legacy\nfastMode=1\n";
    check(VmConfig::Load(file.string(), loaded) && loaded.fastMode && !loaded.bootHle,
        "legacy configuration without bootHle stays off");
    std::filesystem::remove(file);
    std::printf("Machine settings tests: %d failed\n",failed);
    return failed?1:0;
}
