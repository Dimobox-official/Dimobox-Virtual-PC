#include "PcModem.h"
#include "PcMachine.h"
#include <algorithm>
#include <cstring>

PcModem::PcModem(PcMachine& m) : machine(m)
{
    available = m.config.network && m.config.networkMode == "user";
    ppp.onByte = [this](uint8_t b) { Enqueue(b); };
    ppp.onIp = [this](const uint8_t* ip, size_t n) {
        if (!nat || n < 20 || n > 1500 || (ip[0] >> 4) != 4 ||
            (ip[0] & 15) < 5 || size_t(ip[0] & 15) * 4 > n ||
            (size_t(ip[2]) * 256 + ip[3]) != n ||
            std::memcmp(ip + 12, "\x0a\x00\x02\x0f", 4) != 0) return;
        // Adapt the negotiated point-to-point IPv4 link to the existing NAT.
        std::vector<uint8_t> frame(14 + n, 0);
        std::memcpy(frame.data() + 6, nat->guestMac, 6);
        frame[12] = 8;
        std::memcpy(frame.data() + 14, ip, n);
        nat->Send(frame.data(), frame.size());
    };
    Reset();
}

PcModem::~PcModem() = default;

void PcModem::Defaults()
{
    echo = verbose = dtrHangup = true;
    quiet = false;
    escape = '+';
    guard = 50;
}

void PcModem::Disconnect()
{
    if (nat) delta |= 8;
    nat.reset();
    ppp.Reset();
    pluses = 0;
    dataMode = false;
}

void PcModem::Reset()
{
    Disconnect();
    Defaults();
    command.clear();
    rx.clear();
    overflow = invalid = txIrq = irqHigh = false;
    dll = 1;
    dlm = ier = lcr = mcr = scratch = fifo = delta = 0;
    lastByte = pollAt = {};
}

void PcModem::Enqueue(uint8_t value)
{
    if (rx.size() < 65536) rx.push_back(value);
    else overflow = true;
}

void PcModem::Text(const std::string& value)
{
    for (unsigned char c : value) Enqueue(c);
}

void PcModem::Result(int code)
{
    if (quiet) return;
    if (!verbose) { Text(std::to_string(code) + "\r"); return; }
    const char* text = code == 0 ? "OK" : code == 1 ? "CONNECT" :
        code == 3 ? "NO CARRIER" : code == 7 ? "BUSY" : "ERROR";
    Text("\r\n");
    Text(text);
    Text("\r\n");
}

void PcModem::Execute()
{
    std::string line;
    line.swap(command);
    if (invalid) { invalid = false; Result(4); return; }
    if (line.empty()) return;
    if (line.size() < 2 || line[0] != 'A' || line[1] != 'T') { Result(4); return; }
    size_t i = 2;
    auto digit = [&]() { return i < line.size() && line[i] >= '0' && line[i] <= '9'; };
    auto number = [&]() {
        int n = 0;
        while (digit()) n = std::min(1000, n * 10 + (line[i++] - '0'));
        return n;
    };
    while (i < line.size())
    {
        char op = line[i++];
        if (op == 'D')
        {
            if (i < line.size() && (line[i] == 'T' || line[i] == 'P')) ++i;
            std::string dial;
            for (; i < line.size(); ++i)
            {
                if (digit()) dial += line[i];
                else if (std::strchr("(),-W", line[i]) == nullptr) { Result(4); return; }
            }
            if (nat) { Result(7); return; }
            if (dial != "555" || !available)
            {
                Result(3);
                return;
            }
            nat = std::make_unique<PcNat>();
            nat->Configure("user", machine.config.dnsServer, "", "127.0.0.1", "");
            if (!nat->Error().empty()) { Disconnect(); Result(3); return; }
            delta |= 8;
            dataMode = true;
            Result(1);
            // Preserve byte order. The complete CONNECT line precedes the first LCP frame.
            pollAt = lastByte = Clock::now();
            ppp.Start();
            return;
        }
        if (op == 'S')
        {
            if (!digit()) { Result(4); return; }
            const int reg = number();
            if (i >= line.size()) { Result(4); return; }
            const char action = line[i++];
            if (action == '?')
            {
                int value = reg == 2 ? escape : reg == 12 ? guard : reg == 3 ? 13 : reg == 4 ? 10 : reg == 5 ? 8 : 0;
                Text("\r\n" + std::to_string(value + 1000).substr(1) + "\r\n");
            }
            else if (action == '=' && digit())
            {
                int value = number();
                if (value > 255) { Result(4); return; }
                if (reg == 2) escape = (uint8_t)value;
                if (reg == 12) guard = (uint8_t)value;
            }
            else { Result(4); return; }
            continue;
        }
        if (op == '&' || op == '\\' || op == '%')
        {
            if (i == line.size()) { Result(4); return; }
            const char sub = line[i++];
            int n = number();
            if (op == '&' && sub == 'F') Defaults();
            else if (op == '&' && sub == 'D') dtrHangup = n >= 2;
            else if (!std::strchr("CKRSQWYTJNLAGBV", sub)) { Result(4); return; }
            continue;
        }
        const int n = number();
        switch (op)
        {
        case 'T': case 'P': case 'B': case 'L': case 'M': case 'X': case 'W': case 'Y': break;
        case 'E': echo = n != 0; break;
        case 'Q': quiet = n != 0; break;
        case 'V': verbose = n != 0; break;
        case 'Z': Disconnect(); Defaults(); break;
        case 'H': if (!n) Disconnect(); break;
        case 'I': Text("\r\nDimobox Virtual Modem 33600\r\n"); break;
        case 'A': Result(3); return;
        case 'O':
            if (!nat) { Result(3); return; }
            dataMode = true;
            Result(1);
            return;
        default: Result(4); return;
        }
    }
    Result(0);
}

void PcModem::Transmit(uint8_t value)
{
    if (dataMode)
    {
        const auto now = Clock::now();
        const auto delay = std::chrono::milliseconds(20 * guard);
        const auto gap = now - lastByte;
        lastByte = now;
        if (value == escape && escape <= 127 &&
            ((!pluses && gap >= delay) || (pluses && pluses < 3 && gap < delay)))
        {
            ++pluses;
            return;
        }
        while (pluses) { ppp.Receive(escape); --pluses; }
        ppp.Receive(value);
        return;
    }
    if (value == '\n') return;
    if (echo) Enqueue(value);
    if (value == '\r') { Execute(); return; }
    if (value == 8) { if (!command.empty()) command.pop_back(); return; }
    if (value < 33 || value > 126) return;
    if (command.size() >= 160) { invalid = true; return; }
    command += (char)(value >= 'a' && value <= 'z' ? value - 32 : value);
}

uint8_t PcModem::Lines() const
{
    if (mcr & 0x10)
        return (uint8_t)(((mcr & 1) << 5) | ((mcr & 2) << 3) | ((mcr & 12) << 4));
    return nat ? 0xB0 : 0x30;
}

uint8_t PcModem::Reason() const
{
    if ((ier & 4) && overflow) return 6;
    if ((ier & 1) && !rx.empty()) return 4;
    if ((ier & 2) && txIrq) return 2;
    if ((ier & 8) && delta) return 0;
    return 1;
}

void PcModem::Irq()
{
    bool pending = (mcr & 8) && Reason() != 1;
    if (pending && !irqHigh) machine.RaiseIrq(3);
    irqHigh = pending;
}

uint8_t PcModem::Read(unsigned reg)
{
    uint8_t v = 0;
    switch (reg)
    {
    case 0:
        if (lcr & 0x80) return dll;
        if (!rx.empty()) { v = rx.front(); rx.pop_front(); }
        break;
    case 1: return (lcr & 0x80) ? dlm : ier;
    case 2:
        v = Reason();
        if (v == 2) txIrq = false;
        if (fifo) v |= 0xC0;
        break;
    case 3: return lcr;
    case 4: return mcr;
    case 5: v = uint8_t(0x60 | (!rx.empty() ? 1 : 0) | (overflow ? 2 : 0)); overflow = false; break;
    case 6: v = Lines() | delta; delta = 0; break;
    case 7: return scratch;
    }
    Irq();
    return v;
}

void PcModem::Write(unsigned reg, uint8_t value)
{
    switch (reg)
    {
    case 0:
        if (lcr & 0x80) { dll = value; break; }
        txIrq = false;
        Irq();
        if (mcr & 0x10) Enqueue(value);
        else Transmit(value);
        txIrq = true;
        break;
    case 1:
        if (lcr & 0x80) { dlm = value; break; }
        if (!(ier & 2) && (value & 2)) txIrq = true;
        ier = value & 15;
        break;
    case 2:
        fifo = value & 1;
        if (value & 2) { rx.clear(); overflow = false; }
        break;
    case 3: lcr = value; break;
    case 4:
    {
        const uint8_t old = Lines();
        if ((mcr & 1) && !(value & 1) && !(mcr & 16) && !(value & 16) && dtrHangup && nat)
        {
            Disconnect();
            rx.clear();
            command.clear();
            invalid = false;
            Result(3);
        }
        mcr = value & 31;
        delta |= ((old ^ Lines()) >> 4) & 11;
        if ((old & 64) && !(Lines() & 64)) delta |= 4;
        break;
    }
    case 7: scratch = value; break;
    }
    Irq();
}

void PcModem::Update()
{
    if (!nat || !dataMode) return;
    const auto now = Clock::now();
    if (now < pollAt) return;
    pollAt = now + std::chrono::milliseconds(1);
    if (pluses && now - lastByte >= std::chrono::milliseconds(20 * guard))
    {
        if (pluses == 3) { dataMode = false; pluses = 0; Result(0); Irq(); return; }
        while (pluses) { ppp.Receive(escape); --pluses; }
    }
    if (ppp.IsOpen() && rx.size() < 32768)
    {
        nat->Poll();
        while (!nat->incoming.empty() && rx.size() < 32768)
        {
            const auto& frame = nat->incoming.front();
            if (frame.size() >= 34 && frame[12] == 8 && frame[13] == 0)
                ppp.SendIp(frame.data() + 14, frame.size() - 14);
            nat->incoming.pop_front();
        }
    }
    Irq();
}

