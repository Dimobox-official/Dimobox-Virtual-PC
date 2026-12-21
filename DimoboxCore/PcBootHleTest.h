#pragma once
#include "PcMachine.h"
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>

// Same tests on the Windows executable and Android dimocli. Execute actual
// guest instructions with two separate machines and compare architectural state.
inline int TestBootHle()
{
    PcConfig cfg;
    cfg.ramMb = 16;
    cfg.cpus = 1;
    cfg.postDelayMs = 0;
    cfg.hwAccel = false;
    cfg.jit = false;
    auto ref = std::make_unique<PcMachine>(cfg);
    cfg.bootHle = true;
    auto opt = std::make_unique<PcMachine>(cfg);
    int failed = 0, passed = 0;
    auto check = [&](bool ok, const char* name) {
        std::printf("%s %s\n", ok ? "PASS" : "FAIL", name);
        ok ? ++passed : ++failed;
    };
    auto setup = [](PcMachine& m) {
        m.PowerOn();
        PcCpu& c = m.cpu;
        c.cr0 |= PcCpu::Cr0PG | PcCpu::Cr0PE | PcCpu::Cr0WP;
        c.cr4 |= 0x20;
        c.cr3 = 0x70000;
        c.efer |= PcCpu::EferLme | PcCpu::EferLma;
        c.seg[PcCpu::CS].code64 = true;
        auto entry = [&](unsigned addr, uint64_t value) { std::memcpy(m.ram + addr, &value, 8); };
        std::memset(m.ram + c.cr3, 0, 0x3000);
        entry(0x70000, 0x71003);
        entry(0x71000, 0x72003);
        entry(0x72000, 0x83);
        entry(0x72008, 0x200083);
        entry(0x72010, 0x83);  // 4 MiB aliases 0
        entry(0x72018, 0x200081); // 6 MiB aliases 2 MiB, read-only
        c.FlushTlb();
    };
    setup(*ref);
    setup(*opt);
    check(!ref->BootHleActive() && opt->BootHleActive(), "boot HLE opt-in");
    const unsigned src = 0x110000, dst = 0x120000;
    auto exec = [](PcMachine& m, std::initializer_list<uint8_t> op, uint64_t si, uint64_t di,
                   uint64_t count, uint64_t ax, uint32_t flags) {
        auto& c = m.cpu;
        std::memcpy(m.ram + 0x6000, op.begin(), op.size());
        c.SetRip(0x6000);
        c.eflags = flags | 2;
        c.g[PcCpu::ESI] = si;
        c.g[PcCpu::EDI] = di;
        c.g[PcCpu::ECX] = count;
        c.g[PcCpu::EAX] = ax;
        try { c.Execute64(); }
        catch (const PcFault& f) { return int(f.vector) | (int(f.error) << 8); }
        return 0;
    };
    auto test = [&](const char* name, std::initializer_list<uint8_t> op, uint64_t si,
                    uint64_t di, uint64_t n, uint64_t value = 0, uint32_t flags = 0, int fault = 0) {
        for (auto* vm : { ref.get(), opt.get() })
        {
            for (unsigned i = 0; i < 0x10000; ++i)
                vm->ram[src+i] = vm->ram[dst+i] = uint8_t(i % 191);
            vm->ram[dst+6209] = 253;
            vm->cpu.FlushTlb();
        }
        int a = exec(*ref, op, si, di, n, value, flags);
        int b = exec(*opt, op, si, di, n, value, flags);
        const auto& x = ref->cpu;
        const auto& y = opt->cpu;
        check(a == fault && a == b && x.Rip() == y.Rip() && x.eflags == y.eflags &&
            x.cr2 == y.cr2 && x.cr2High == y.cr2High && !std::memcmp(x.g, y.g, sizeof(x.g)) &&
            !std::memcmp(ref->ram + src, opt->ram + src, 0x20000) &&
            !std::memcmp(ref->ram + 0x3FE000, opt->ram + 0x3FE000, 0x2000) &&
            !std::memcmp(ref->ram + 0x70000, opt->ram + 0x70000, 0x3000), name);
    };
    test("MOVSB multiple pages", {0xF3,0xA4}, src+8, dst+2, 12345);
    test("MOVSW split element", {0x66,0xF3,0xA5}, src+17, dst+3, 7003);
    test("MOVSD unaligned", {0xF3,0xA5}, src+1, dst+11, 3505);
    test("MOVSQ", {0xF3,0x48,0xA5}, src, dst, 1808);
    test("MOVSB forward alias propagates", {0xF3,0xA4}, src, src+0x400001, 9200);
    test("MOVSB backward alias", {0xF3,0xA4}, src+5, src+0x400000, 8111);
    test("STOSB", {0xF3,0xAA}, src, dst+73, 12345, 0x55);
    test("STOSW", {0x66,0xF3,0xAB}, src, dst+1, 2999, 0x1234);
    test("STOSD", {0xF3,0xAB}, src, dst+3, 2201, 0xABCD1234);
    test("STOSQ", {0xF3,0x48,0xAB}, src, dst, 2031, 0x1234567887654321ull);
    test("SCASB hit", {0xF2,0xAE}, src, dst, 16000, 253);
    test("SCASB miss", {0xF2,0xAE}, src, dst, 16000, 254);
    test("CMPSB mismatch", {0xF3,0xA6}, src, dst, 10000);
    test("CMPSQ equal", {0xF3,0x48,0xA7}, src, dst, 750);
    test("CMPSQ mismatch second page", {0xF3,0x48,0xA7}, src, dst, 1100);
    test("CMPSW mismatch unaligned", {0x66,0xF3,0xA7}, src+1, dst+1, 4200);
    test("REPNE CMPSB exhausted", {0xF2,0xA6}, src+1, dst, 9000);
    test("REPNE SCASW hit", {0x66,0xF2,0xAF}, 0, dst, 4096, 0x3534);
    test("REPNE SCASD unaligned miss", {0xF2,0xAF}, 0, dst+1, 4096, 0xF0FF00FF);
    test("REPNE SCASQ hit", {0xF2,0x48,0xAF}, 0, dst, 4096, 0x2726252423222120ull);
    test("REPE SCASD consecutive zeros", {0xF3,0xAF}, 0, 0x3FE000, 2048);
    test("REPE SCASQ first unequal", {0xF3,0x48,0xAF}, 0, dst, 500, 0x0706050403020100ull);
    test("destination write protection", {0xF3,0xA4}, src, 0x5FF000, 4144, 0, 0, 14 | (3 << 8));
    test("source not present", {0xF3,0xA4}, 0x7FF000, dst, 4192, 0, 0, 14);
    check(opt->cpu.g[PcCpu::ECX] == 96 && opt->cpu.cr2 == 0x800000, "restart at first faulting element");
    auto& h = opt->bootHleStats;
    check(h.copyBytes && h.fillBytes && h.scanBytes, "all RAM paths exercised");
    test("direction flag", {0xF3,0xA4}, src+4000, dst+4000, 4000, 0, PcCpu::FlagDF);
    test("reverse MOVSD across pages", {0xF3,0xA5}, src+12001, dst+12007, 2700, 0, PcCpu::FlagDF);
    test("reverse STOSQ across pages", {0xF3,0x48,0xAB}, src, dst+12006, 1100, 0x1122334455667788ull, PcCpu::FlagDF);
    test("reverse MOVSB propagates", {0xF3,0xA4}, src+16023, src+16000, 11500, 0, PcCpu::FlagDF);
    test("reverse MOVSD partial overlap", {0xF3,0xA5}, src+16003, src+16000, 1100, 0, PcCpu::FlagDF);
    test("forward MOVSD propagates", {0xF3,0xA5}, src, src+12, 3400);
    test("forward MOVSQ partial overlap", {0xF3,0x48,0xA5}, src, src+3, 505);
    const auto copied = h.copyBytes;
    test("zero count unmapped", {0xF3,0xA4}, 0x800000, dst, 0);
    test("address override", {0x67,0xF3,0xA4}, src, dst, 4096);
    test("single step", {0xF3,0xA4}, src, dst, 4096, 0, PcCpu::FlagTF);
    opt->cpu.instructions = opt->bootHleStart + PcMachine::BootHleBudget;
    test("boot window expired", {0xF3,0xA4}, src, dst, 4096);
    check(copied == h.copyBytes && !ref->bootHleStats.copyBytes, "fallback stays scalar");
    opt->config.fastMode = true;
    test("desktop RAM after boot budget", {0xF3,0xA4}, src, dst, 8192);
    check(h.copyBytes > copied && !opt->BootHleActive(), "desktop path independent of boot timer");
    for (auto* vm : {ref.get(), opt.get()})
    {
        const uint64_t mapping = uint64_t(vm->lfb) | 0x83;
        std::memcpy(vm->ram + 0x72020, &mapping, 8);
        vm->vga.vbe.enabled = true;
        std::memset(vm->vram.data(), 0x37, 65536);
    }
    const auto beforeVideo = h.copyBytes;
    test("RAM to VBE", {0xF3,0xA5}, src+7, 0x80000B, 5520);
    check(h.copyBytes > beforeVideo && !std::memcmp(ref->vram.data(), opt->vram.data(), 65536), "accelerated framebuffer and guard bytes");
    test("VBE to RAM", {0xF3,0xA4}, 0x800013, dst+8, 21780);
    test("VBE scroll", {0xF3,0xA5}, 0x805000, 0x806000, 5010, 0, PcCpu::FlagDF);
    test("VBE patterned fill", {0xF3,0xAB}, 0, 0x802000, 5200, 0xDEADBEEF);
    check(!std::memcmp(ref->vram.data(), opt->vram.data(), 65536), "scroll and fill match scalar");
    // Measure guest REP MOVSD only. No display driver or Android compositor
    // participates in this test, so the timings must not be reported as FPS.
    constexpr size_t frameBytes = 1280 * 720 * 4;
    for (int pass = 0; pass < 4; ++pass)
    {
        auto& m = pass == 1 || pass == 2 ? *opt : *ref;
        // The earlier alias tests mapped 4 MiB back to address zero. The
        // 720p source crosses that boundary and needs an identity mapping.
        const uint64_t sourceTail = 0x400083;
        std::memcpy(m.ram + 0x72010, &sourceTail, 8);
        const uint64_t nextPage = (uint64_t(m.lfb) + 0x200000) | 0x83;
        std::memcpy(m.ram + 0x72028, &nextPage, 8);
        m.cpu.FlushTlb();
        for (size_t i = 0; i < frameBytes; ++i) m.ram[0x100000+i] = uint8_t(i * 3 + pass);
        const auto start = std::chrono::steady_clock::now();
        int fault = 0;
        for (int i = 0; i < 8; ++i)
            fault |= exec(m, {0xF3,0xA5}, 0x100000, 0x800000, frameBytes / 4, 0, 0);
        const auto ms = std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start).count();
        check(!fault && !m.BootHleActive() && !m.cpu.g[PcCpu::ECX] &&
              !std::memcmp(m.vram.data(), m.ram + 0x100000, frameBytes), "desktop VBE full copy");
        std::printf("BENCH desktop REP MOVSD fast=%d bytes=%zu ms=%.3f\n", int(m.config.fastMode), frameBytes * 8, ms);
    }
    opt->config.fastMode = false;
    setup(*ref);
    setup(*opt);
    check(opt->BootHleActive() && !h.copyBytes && !h.scanBytes && !h.fillBytes, "power-on re-arms HLE");
    for (int pass = 0; pass < 4; ++pass)
    {
        auto& m = pass == 1 || pass == 2 ? *opt : *ref;
        auto begin = std::chrono::steady_clock::now();
        for (int i = 0; i < 256; ++i)
        {
            exec(m, {0xF3,0xAA}, 0, src, 65536, i, 0);
            exec(m, {0xF3,0xA4}, src, dst, 65536, 0, 0);
        }
        double ms = std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-begin).count();
        std::printf("BENCH RAM REP HLE=%d bytes=33554432 ms=%.3f\n", int(m.BootHleActive()), ms);
        if (m.ram[dst+65535] != 255 || std::memcmp(m.ram+src, m.ram+dst, 65536)) ++failed;
    }
    {
        setup(*opt);
        auto& c = opt->cpu;
        c.cr4 |= 0x80; // PGE
        auto put = [&](unsigned addr, uint64_t value) { std::memcpy(opt->ram + addr, &value, 8); };
        put(0x70000 + 511 * 8, 0x71003);
        put(0x72008, 0x200183); // global mapping
        constexpr uint64_t upper = 0xFFFFFF8000000000ull;
        c.Translate64(0x1000, false, false);
        c.Translate64(upper + 0x2000, false, false);
        c.Translate64(0x203000, false, false);
        c.FlushTlbKernelOnly();
        check(c.tlb64[1].tag && !c.tlb64[2].tag && c.tlb64[515].tag, "kernel flush keeps user and global");
        c.FlushTlbUser();
        check(!c.tlb64[1].tag && c.tlb64[515].tag, "process switch keeps global only");
        c.Translate64(0x603000, false, false);
        c.Translate64(0x203000, false, false);
        c.FlushTlbUser();
        check(c.tlb64[515].tag == 516, "global replaces non-global in same slot");
        c.Translate64(0x603000, false, false);
        c.FlushTlbUser();
        check(!c.tlb64[515].tag, "non-global replaces global in same slot");
        for (unsigned i = 0; i < 1024; ++i) c.Translate64(0x400000 + (i << 12), false, false);
        c.FlushTlbUser();
        bool empty = true;
        for (auto& t : c.tlb64) if (t.tag) empty = false;
        check(empty, "all non-global slots invalidated");
        for (int pass = 0; pass < 3; ++pass)
        {
            const auto start = std::chrono::steady_clock::now();
            for (unsigned i = 0; i < 200000; ++i)
            {
                c.Translate64((i & 511u) << 12, false, false);
                c.FlushTlbUser();
            }
            const double ms = std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start).count();
            std::printf("BENCH TLB switches=200000 ms=%.3f\n", ms);
        }
    }
    std::printf("Boot HLE tests: %d passed, %d failed\n", passed, failed);
    return failed ? 1 : 0;
}

class PcCpuTestAccess
{
public:
    static bool MixedWriteAliases(PcCpu& c, uint8_t* ram)
    {
        constexpr unsigned at = 0x300000;
        c.CachePage(0x002000, at, true, false);
        c.CachePage(0x007000, at, true, true);
        c.CachePage(0x00A000, at + 4096, true, false);
        c.Cache64(0xFFFF80000000D000ull, at, true);
        c.ForgetWriteHost(ram + at);
        if (c.writePages[2].tag || c.writePages[7].tag || c.write64[13].tag ||
            !c.writePages[10].tag || c.writePages[10].host != ram + at + 4096) return false;
        c.FlushHostPages();
        c.CachePage(0x002000, at + 4096, true, false);
        c.Cache64(0xD000, at + 4096, true);
        c.ForgetWriteHost(ram + at + 4096);
        return !c.writePages[2].tag && !c.write64[13].tag;
    }
};

// Model RAM pages becoming executable while other guest virtual addresses
// still have cached write access to them. Never use host pointers as keys
// without also testing physical aliases and collisions.
inline int TestWriteAliases()
{
    PcConfig cfg;
    cfg.ramMb = 32;
    cfg.cpus = 1;
    cfg.hwAccel = false;
    cfg.postDelayMs = 0;
    auto m = std::make_unique<PcMachine>(cfg);
    m->PowerOn();
    auto& c = m->cpu;
    c.cr0 |= PcCpu::Cr0PG | PcCpu::Cr0PE;
    c.FlushTlb();
    constexpr uint32_t base = 0x200000;
    constexpr uint64_t top = 0xFFFF800000000000ull;
    c.Cache64(top + 0x1000, base, true);
    c.Cache64(0x2000, base, true);
    c.Cache64(0x3000, base + 4096, true);
    c.Cache64(0x4000, base, false);
    c.ForgetWriteHost(m->ram + base);
    if (c.Host64(c.write64, top + 0x1000) || c.Host64(c.write64, 0x2000) ||
        c.Host64(c.write64, 0x3000) != m->ram + base + 4096 ||
        c.Host64(c.read64, 0x4000) != m->ram + base) return 1;
    std::puts("PASS write aliases, unrelated mappings and read cache");
    // Alternate aliases, overwrites of the same slot, full and partial clears.
    uint32_t rnd = 1234567;
    auto random = [&]() { rnd = rnd * 1664525u + 1013904223u; return rnd; };
    for (unsigned round = 0; round < 2000; ++round)
    {
        if (!(round % 127)) c.FlushHostPages();
        if (!(round % 211)) c.FlushTlb();
        uint32_t target = base + ((random() >> 16) & 4095) * 4096;
        for (int j = 0; j < 31; ++j)
        {
            const uint64_t lin = ((j & 1) ? top : 0) + (uint64_t(random() >> 9) << 12);
            const uint32_t phys = j % 3 ? target : base + ((random() >> 16) & 4095) * 4096;
            c.Cache64(lin, phys, true);
        }
        uint64_t expected[PcCpu::HostPages64];
        for (int i = 0; i < PcCpu::HostPages64; ++i)
        {
            const auto& slot = c.write64[i];
            const auto lin = ((slot.tag & ~(1ull << 63)) - 1) << 12;
            expected[i] = slot.tag && (uintptr_t(slot.host) + uintptr_t(lin) != uintptr_t(m->ram + target)) ? slot.tag : 0;
        }
        c.ForgetWriteHost(m->ram + target);
        for (int i = 0; i < PcCpu::HostPages64; ++i)
            if (c.write64[i].tag != expected[i]) return 2;
    }
    std::puts("PASS 2000 invalidations compared with full scan");
    if (!PcCpuTestAccess::MixedWriteAliases(c, m->ram)) return 4;
    std::puts("PASS shared physical mapping across legacy and long mode");
    for (int pass = 0; pass < 3; ++pass)
    {
        c.FlushHostPages();
        const auto start = std::chrono::steady_clock::now();
        unsigned checksum = 0;
        for (unsigned i = 0; i < 80000; ++i)
        {
            const uint32_t p = (random() >> 16) & 4095;
            const uint64_t lin = top + (uint64_t(i & 4095) << 12);
            c.Cache64(lin, base + p * 4096, true);
            c.ForgetWriteHost(m->ram + base + (p ^ (i & 1)) * 4096);
            checksum += c.Host64(c.write64, lin) != nullptr;
        }
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        std::printf("write cache 80000 fills + invalidations: %.3f ms checksum=%u\n", ms, checksum);
        if (checksum != 40000) return 3;
    }
    return 0;
}
