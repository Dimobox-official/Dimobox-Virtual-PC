#pragma once

#include <array>
#include <cstdint>
#include <deque>
#include <functional>
#include <vector>

class PcState;

// AHA-1542A: ISA, порты 330h..332h, IRQ 11, DMA 6, ID адаптера 7.
// 24-битные mailbox/CCB, LUN 0, до семи накопителей. Без option ROM и target mode.
class PcScsi
{
public:
    struct Target
    {
        uint64_t blocks = 0;
        uint32_t blockSize = 512;
        bool cd = false;
        bool readOnly = false;
        std::function<bool(uint64_t, uint32_t, uint8_t*)> read;
        std::function<bool(uint64_t, uint32_t, const uint8_t*)> write;
        std::function<void()> flush;
    };

    using ReadMemory = std::function<bool(uint32_t, void*, size_t)>;
    using WriteMemory = std::function<bool(uint32_t, const void*, size_t)>;
    PcScsi(ReadMemory read, WriteMemory write, std::function<void()> irq)
        : readMemory(read), writeMemory(write), raiseIrq(irq) {}

    bool enabled = false;
    std::array<Target, 7> targets;
    bool Handles(uint16_t port) const { return enabled && port >= 0x330 && port <= 0x332; }
    uint8_t Read(uint16_t port);
    void Write(uint16_t port, uint8_t value);
    void Reset();
    void Update();
    void Snapshot(PcState& s);

private:
    ReadMemory readMemory;
    WriteMemory writeMemory;
    std::function<void()> raiseIrq;
    uint8_t status = 0x30, interrupts = 0, command = 0;
    uint8_t mailboxes = 0, incoming = 0, wanted = 0;
    uint32_t mailboxBase = 0;
    bool commandPending = false, scanning = false, mboInterrupt = false;
    std::vector<uint8_t> params;
    std::deque<uint8_t> reply;
    std::array<std::array<uint8_t, 18>, 7> sense{};

    void Interrupt(uint8_t bits);
    void Execute();
    uint8_t Ccb(uint32_t address);
    bool Transfer(uint32_t address, const uint8_t* ccb, std::vector<uint8_t>& data, bool toGuest);
    uint8_t Scsi(unsigned target, const uint8_t* cdb, uint8_t length, std::vector<uint8_t>& data, bool& toGuest);
};
