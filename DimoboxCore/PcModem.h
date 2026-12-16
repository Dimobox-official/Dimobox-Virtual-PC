#pragma once
#include "PcPpp.h"
#include <chrono>
#include <deque>
#include <memory>
#include <string>

class PcNat;
class PcMachine;

// Optional COM2 (16550A), with an internal Hayes command interpreter.
// All calls run under the machine's device lock. No physical line or host COM.
class PcModem
{
public:
    explicit PcModem(PcMachine& machine);
    ~PcModem();
    void Reset();
    uint8_t Read(unsigned reg);
    void Write(unsigned reg, uint8_t value);
    void Update();

private:
    using Clock = std::chrono::steady_clock;
    PcMachine& machine;
    bool available = false;
    std::unique_ptr<PcNat> nat;
    PcPpp ppp;
    std::deque<uint8_t> rx;
    std::string command;
    bool echo = true, verbose = true, quiet = false, dtrHangup = true;
    bool dataMode = false, txIrq = false, irqHigh = false, overflow = false;
    bool invalid = false;
    uint8_t dll = 1, dlm = 0, ier = 0, lcr = 0, mcr = 0, scratch = 0, fifo = 0;
    uint8_t delta = 0, pluses = 0, escape = '+', guard = 50;
    Clock::time_point lastByte{}, pollAt{};

    void Enqueue(uint8_t value);
    void Text(const std::string& value);
    void Result(int code);
    void Defaults();
    void Disconnect();
    void Execute();
    void Transmit(uint8_t value);
    uint8_t Lines() const;
    uint8_t Reason() const;
    void Irq();
};

