#include "PcScsi.h"
#include "PcPci.h"
#include "PcState.h"
#include <cstdio>
#include <cstring>
#include <stdexcept>

static int passed = 0;
static void Check(bool ok, const char* text)
{
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", text);
    if (!ok) throw std::runtime_error(text);
    passed++;
}

int main()
{
    try
    {
        std::vector<uint8_t> ram(1 << 20), disk(16 * 512);
        unsigned writes = 0, irqs = 0;
        PcScsi s(
            [&](uint32_t at, void* b, size_t n) { if (uint64_t(at) + n > ram.size()) return false; std::memcpy(b, ram.data() + at, n); return true; },
            [&](uint32_t at, const void* b, size_t n) { if (uint64_t(at) + n > ram.size()) return false; std::memcpy(ram.data() + at, b, n); return true; },
            [&]() { irqs++; });
        s.enabled = true;
        s.Reset();
        Check(s.Read(0x330) == 0x30 && s.Read(0x332) == 0, "AHA reset status");
        s.Write(0x331, 0x0B);
        Check((s.Read(0x330) & 4) && s.Read(0x331) == 0x40 && s.Read(0x331) == 4 && s.Read(0x331) == 7,
            "DMA6, IRQ11 and adapter ID7");
        Check(s.Read(0x332) == 0x84 && irqs == 1, "command completion interrupt");
        s.Write(0x330, 0x20);
        Check(s.Read(0x332) == 0, "interrupt reset");
        for (auto& t : s.targets)
        {
            t.blocks = 16;
            t.read = [&](uint64_t lba, uint32_t n, uint8_t* b) { std::memcpy(b, disk.data() + lba * 512, n * 512); return true; };
            t.write = [&](uint64_t lba, uint32_t n, const uint8_t* b) { writes++; std::memcpy(disk.data() + lba * 512, b, n * 512); return true; };
        }
        s.Write(0x331, 0x0A);
        bool seven = true;
        for (int i = 0; i < 7; i++) seven &= s.Read(0x331) == 1;
        Check(seven && s.Read(0x331) == 0, "seven target IDs and reserved adapter ID");
        s.Write(0x330, 0x20);
        auto put24 = [&](unsigned at, uint32_t v) { ram[at] = uint8_t(v >> 16); ram[at + 1] = uint8_t(v >> 8); ram[at + 2] = uint8_t(v); };
        s.Write(0x331, 1);
        for (uint8_t v : { 1, 0, 0x10, 0 }) s.Write(0x331, v);
        Check((s.Read(0x330) & 0x20) == 0, "mailbox initialized");
        s.Write(0x330, 0x20);
        auto submit = [&](uint8_t op, uint32_t bytes, uint8_t target = 0, bool sg = false)
        {
            std::fill(ram.begin() + 0x2000, ram.begin() + 0x2040, 0);
            ram[0x2000] = sg ? 2 : 0; ram[0x2001] = target << 5;
            ram[0x2002] = op == 0xA8 || op == 0xAA ? 12 : op >= 0x20 ? 10 : 6;
            ram[0x2003] = 18;
            put24(0x2004, bytes); put24(0x2007, sg ? 0x4000 : 0x3000);
            ram[0x2012] = op;
            if (op == 0x12) ram[0x2016] = 36;
            if (op == 8 || op == 0x0A) ram[0x2016] = 1;
            if (op == 0x28 || op == 0x2A) ram[0x201A] = 1;
            if (op == 0xA8 || op == 0xAA) ram[0x201B] = 1;
            if (op == 0x43 || op == 0x5A) ram[0x201A] = uint8_t(bytes);
            if (op == 0x5A) ram[0x2014] = target == 6 ? 0x2A : 4;
            ram[0x1004] = 0; ram[0x1000] = 1; put24(0x1001, 0x2000);
            s.Write(0x330, 0x20); s.Write(0x331, 2);
        };
        submit(0x12, 36);
        Check(ram[0x1000] == 0 && ram[0x1004] == 1 && !std::memcmp(ram.data() + 0x3008, "DIMOBOX ", 8), "INQUIRY via CCB/mailbox");
        submit(0x25, 8);
        Check(ram[0x3003] == 15 && ram[0x3006] == 2, "READ CAPACITY");
        for (unsigned i = 0; i < 512; i++) ram[0x3000 + i] = uint8_t(i ^ 0x5A);
        submit(0x0A, 512);
        Check(writes == 1 && disk[37] == uint8_t(37 ^ 0x5A), "WRITE6 stores data");
        std::fill(ram.begin() + 0x3000, ram.begin() + 0x3200, 0);
        submit(8, 512);
        Check(ram[0x3000 + 37] == uint8_t(37 ^ 0x5A) && ram[0x1004] == 1, "READ6 returns data");
        submit(0x28, 512);
        Check(ram[0x1004] == 1, "READ10");
        ram[0x3000] = 0xFF;
        submit(0x28, 1);
        Check(ram[0x1004] == 4 && ram[0x200E] == 0x12 && ram[0x3000] == 0xFF,
            "short DMA buffer rejected before overwriting RAM");
        put24(0x4000, 256); put24(0x4003, 0x5000); put24(0x4006, 256); put24(0x4009, 0x6000);
        submit(8, 12, 0, true);
        Check(ram[0x1004] == 1 && ram[0x5025] == disk[37] && ram[0x6025] == disk[293], "scatter/gather across two spans");
        put24(0x4009, 0xFFFFF0);
        submit(0x0A, 12, 0, true);
        Check(ram[0x1004] == 4 && ram[0x200E] == 0x12 && writes == 1, "bad DMA range does not write to disk");
        submit(0x12, 36, 7);
        Check(ram[0x1004] == 4 && ram[0x200E] == 0x11, "missing target selection timeout");
        submit(0xFF, 0);
        Check(ram[0x200F] == 2 && ram[0x201E] == 5 && ram[0x2028] == 0x20, "invalid command CHECK CONDITION and auto-sense");
        s.targets[0].readOnly = true;
        submit(0x0A, 512);
        Check(ram[0x200F] == 2 && writes == 1, "write protected target");
        s.targets[0].readOnly = false;
        submit(0x5A, 40);
        Check(ram[0x1004] == 1 && ram[0x3001] == 38 && ram[0x3007] == 8 &&
            ram[0x300E] == 2 && ram[0x3010] == 4, "MODE SENSE10 disk geometry and block descriptor");
        auto& cd = s.targets[6];
        cd.blocks = 400;
        cd.blockSize = 2048;
        cd.cd = cd.readOnly = true;
        cd.read = [](uint64_t, uint32_t n, uint8_t* b) { std::memset(b, 0xC6, 2048 * n); return true; };
        submit(0x43, 20, 6);
        Check(ram[0x1004] == 1 && ram[0x3001] == 18 && ram[0x3006] == 1 && ram[0x300E] == 0xAA &&
            ram[0x3012] == 1 && ram[0x3013] == 0x90, "SCSI CD-ROM TOC with data track and lead-out");
        submit(0x43, 4, 6);
        Check(ram[0x1004] == 1 && ram[0x3001] == 18 && ram[0x3003] == 1, "TOC truncated to allocation length");
        submit(0x5A, 28, 6);
        Check(ram[0x1004] == 1 && ram[0x3001] == 26 && ram[0x3008] == 0x2A,
            "SCSI CD-ROM MODE SENSE10 capabilities");
        submit(0xA8, 2048, 6);
        Check(ram[0x1004] == 1 && ram[0x3000] == 0xC6 && ram[0x37FF] == 0xC6,
            "SCSI CD-ROM READ12 full sector");
        submit(0xAA, 2048, 6);
        Check(ram[0x1004] == 4 && ram[0x200F] == 2 && writes == 1, "SCSI CD-ROM WRITE12 blocked");
        ram[0x1000] = 1; put24(0x1001, 0x2000); ram[0x1004] = 1;
        s.Write(0x331, 2);
        Check(ram[0x1000] == 1, "full incoming mailbox preserves request");
        ram[0x1004] = 0;
        s.Update();
        Check(ram[0x1000] == 0 && ram[0x1004] == 4, "request retried after incoming mailbox clears");
        s.Write(0x331, 0x1F);
        PcState state; s.Snapshot(state); state.saving = false;
        s.Reset(); s.Snapshot(state); s.Write(0x331, 0xA5);
        Check(state.ok && s.Read(0x331) == 0xA5, "snapshot preserves partial adapter command");
        s.Write(0x330, 0x80);
        Check(s.Read(0x330) == 0x30, "hard reset");
        PcPci pci; pci.enabled = false; pci.Reset();
        pci.Write(0xCF8, 0x80000000, 4);
        Check(!pci.Handles(0xCF8) && pci.Read(0xCFC, 4) == 0xFFFFFFFF && pci.Find(0x8086, 0x1237, 0) == -1, "ISA mode hides PCI");
        pci.enabled = true; pci.Reset();
        Check(pci.ReadConfig(0, 0, 0, 4) == 0x12378086, "PCI default remains available");
        std::printf("Legacy devices: %d passed\n", passed);
        return 0;
    }
    catch (const std::exception& e) { std::fprintf(stderr, "%s\n", e.what()); return 1; }
}
