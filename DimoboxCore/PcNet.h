#pragma once

#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <atomic>
#include <vector>
#include <string>
#include "PcNetworkConfig.h"
#include "PcTap.h"

class PcState;


class PcMachine;


// Сеть «как у QEMU (user mode)»: гость в подсети 10.0.2.0/24, шлюз 10.0.2.2, DNS 10.0.2.3,
// адрес гостя 10.0.2.15 по DHCP. TCP и UDP гостя идут через сокеты Windows хоста (NAT),
// DNS — на DNS-серверы хоста, ARP и DHCP отвечает сам эмулятор. Ping: шлюз и DNS отвечает сам эмулятор,
// остальные адреса — через хост (Windows: IcmpSendEcho, Android/Linux: ping-сокет без root).
class PcNat
{

public:

    PcNat();

    ~PcNat();

    void Configure(const std::string& mode, const std::string& dns, const std::string& forwards,
        const std::string& bind, const std::string& adapter);
    const std::string& Error() const { return networkError; }
    // кадр Ethernet от гостя
    void Send(const uint8_t* frame, size_t length);

    // кадры для гостя (собираются в Poll)
    std::deque<std::vector<uint8_t>> incoming;

    // сокеты хоста: вызывать часто (раз в 1..2 мс)
    void Poll();

    uint8_t guestMac[6] = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x56 };

    friend bool PcNatInternetTest(const char* host);
    friend bool PcNetworkSettingsTest();


private:

    struct Forward;
    struct Peer;
    std::vector<std::unique_ptr<Forward>> listeners;
    std::vector<std::unique_ptr<Peer>> forwardPeers;
    std::unique_ptr<PcTap> tap;
    bool enabled = true;
    std::string networkError;
    uint16_t nextForwardPort = 32768;
    void PollForward();
    struct Tcp;
    struct Udp;
    struct Ping;
    struct PingShared;

    std::map<uint64_t, std::unique_ptr<Tcp>> tcp;
    std::map<uint64_t, std::unique_ptr<Udp>> udp;
    std::vector<std::unique_ptr<Ping>> pings;
    std::shared_ptr<PingShared> pingShared;
#ifdef __ANDROID__
    struct AndroidSockets;
    std::unique_ptr<AndroidSockets> androidSockets;
#endif

    uint32_t dnsServer = 0, hostDnsServer = 0;
    bool winsock = false;
    uint16_t ipId = 1;

    void Arp(const uint8_t* frame, size_t length);
    void Ip(const uint8_t* packet, size_t length);
    void Dhcp(const uint8_t* payload, size_t length);
    void UdpOut(uint32_t src, uint16_t sport, uint32_t dst, uint16_t dport, const uint8_t* data, size_t length);
    void TcpIn(uint32_t src, uint32_t dst, const uint8_t* segment, size_t length);
    void Icmp(uint32_t src, uint32_t dst, const uint8_t* data, size_t length);

    void SendIp(uint8_t protocol, uint32_t src, uint32_t dst, const std::vector<uint8_t>& payload);
    void SendUdp(uint32_t src, uint16_t sport, uint32_t dst, uint16_t dport, const uint8_t* data, size_t length);
    void SendTcp(Tcp& c, uint8_t flags, const uint8_t* data, size_t length);

    void PollTcp(Tcp& c);
    void PollPing();
    void CloseConnections();
};


// Сетевая карта: NE2000 (Realtek RTL8029, PCI 10EC:8029) или Realtek RTL8139 (PCI 10EC:8139, model = 1).
// NE2000: DP8390, 16 КБ буфера, удалённый DMA.
// Порт по умолчанию 300h (как у ISA NE2000), прерывание 10. Драйверы есть в Windows 95/98/XP,
// для DOS — пакетный драйвер NE2000.
class PcNe2000
{

public:


    // снимок состояния (PcSnapshot.cpp): сохранить или восстановить поля
    void Snapshot(PcState& s);
    explicit PcNe2000(PcMachine& machine) : m(machine) {}

    void Reset();

    uint16_t base = 0x300;

    // модель: 0 — NE2000 (RTL8029, DOS и Windows 9x), 1 — Realtek RTL8139 (драйвер есть в Windows 2000/XP/Vista, Linux)
    int model = 0;

    bool Handles(uint16_t port) const { return port >= base && port < base + (model == 1 ? 0x100 : model == 2 ? 0x40 : 0x20); }

    // RTL8139: регистры через память (BAR1)
    uint32_t MmioRead(uint32_t offset, int bytes) { return model == 2 ? E1kRead(offset) : RtlRead(offset, bytes); }

    void MmioWrite(uint32_t offset, uint32_t value, int bytes) { if (model == 2) E1kWrite(offset, value); else RtlWrite(offset, value, bytes); }

    // Intel e1000: размер окна регистров (BAR0)
    static const uint32_t E1kMmioSize = 0x20000;

    uint32_t Read(uint16_t port, int bytes);

    void Write(uint16_t port, uint32_t value, int bytes);

    // приём кадров из NAT и опрос сокетов
    void Update();

    int Irq = 10;

    PcNat nat;

    // «кабель подключён» (переключается из окна ВМ): без него кадры не уходят и не приходят
    std::atomic<bool> cable{ true };


private:

    PcMachine& m;

    uint8_t memory[0x8000] = {};    // 0000..001F PROM, 4000..7FFF буфер
    uint8_t cr = 0x21;
    uint8_t pstart = 0x40, pstop = 0x80, bnry = 0x40, curr = 0x41;
    uint8_t tpsr = 0x40;
    uint16_t tbcr = 0;
    uint8_t isr = 0x80, imr = 0;
    uint16_t rsar = 0, rbcr = 0;
    uint8_t rcr = 0, tcr = 0, dcr = 0;
    uint8_t mar[8] = {};
    uint8_t tsr = 0, rsr = 0;
    double lastPoll = 0;

    uint8_t ReadReg(int reg);

    void WriteReg(int reg, uint8_t v);

    uint8_t RemoteRead();

    void RemoteWrite(uint8_t v);

    void Transmit();

    bool Receive(const std::vector<uint8_t>& frame);

    void UpdateIrq();

    // ---- Realtek RTL8139 ----
    uint32_t rtlTsd[4] = { 0x2000, 0x2000, 0x2000, 0x2000 };
    uint32_t rtlTsad[4] = {};
    uint32_t rtlRbStart = 0;
    uint32_t rtlRcr = 0;
    uint32_t rtlTcr = 0x74000000;       // RTL8139C
    uint16_t rtlImr = 0;
    uint16_t rtlIsr = 0;
    uint16_t rtlCapr = 0xFFF0;
    uint16_t rtlCbr = 0;
    uint8_t rtlCr = 0;
    uint8_t rtlMar[8] = {};
    uint8_t rtl9346 = 0;
    uint8_t rtlConfig[6] = {};
    uint16_t rtlBmcr = 0x3100;
    uint8_t rtlErsr = 0;          // статус раннего приёма: EROK (0), ERGood (3)
    uint16_t rtlErbcr = 0;        // байтов последнего принятого кадра

    // EEPROM 93C46 (64 слова): MAC в словах 7..9, программное чтение через 9346CR
    uint16_t eeprom[64] = {};
    int eeBits = 0;
    uint32_t eeShift = 0;
    int eeOut = 0;
    uint16_t eeData = 0;
    bool eeDo = false;
    bool eeSk = false;
    bool eeCs = false;

    uint32_t RtlRead(uint32_t offset, int bytes);

    void RtlWrite(uint32_t offset, uint32_t value, int bytes);

    uint8_t RtlReadByte(uint32_t offset);

    void RtlWriteByte(uint32_t offset, uint8_t v);

    void RtlReset();

    void RtlTransmit(int index);

    bool RtlReceive(const std::vector<uint8_t>& frame);

    void RtlIrq();

    void EepromWrite(uint8_t v);

    // ---- Intel 82540EM (e1000), PcE1000.cpp ----
    uint32_t e1k[0x6000 / 4] = {};
    uint16_t e1kEeprom[64] = {};
    uint16_t e1kPhy[32] = {};
    std::vector<uint8_t> e1kTx;
    uint32_t e1kIoAddr = 0;
    int e1kEeBits = 0;
    uint32_t e1kEeShift = 0;
    int e1kEeOut = 0;
    uint16_t e1kEeData = 0;
    int e1kEeDataBit = 0;

    struct E1kContext
    {
        uint8_t ipcss = 0, ipcso = 0;
        uint16_t ipcse = 0;
        uint8_t tucss = 0, tucso = 0;
        uint16_t tucse = 0;
        bool ip = false, tcp = false, tse = false;
        uint8_t hdrLen = 0;
        uint16_t mss = 0;
    } e1kCtx;

    bool e1kIxsm = false, e1kTxsm = false, e1kTse = false, e1kLegacyIc = false;

    // о подъёме связи (LSC) уже сообщено: повторные записи CTRL с SLU прерывания не дают (иначе шторм — драйвер
    // Windows на каждое LSC проверяет связь и снова пишет CTRL с SLU, загрузка встаёт на логотипе)
    bool e1kLinkReported = false;
    uint8_t e1kLegacyCso = 0, e1kLegacyCss = 0;

public:
    uint32_t E1kRead(uint32_t offset);

    // отладка (dimocli): счётчики чтений и записей регистров e1000 (индекс — смещение / 4)
    uint32_t e1kReads[0x20000 / 4] = {};
    uint32_t e1kWrites[0x20000 / 4] = {};

    void E1kWrite(uint32_t offset, uint32_t value);

private:
    uint32_t E1kIo(uint32_t offset, uint32_t value, bool write);
    void E1kReset();
    void E1kIrq();
    void E1kCause(uint32_t bits);
    void E1kEecd(uint32_t value);
    void E1kTransmit();
    void E1kSend(std::vector<uint8_t>& frame);
    void E1kSegment(std::vector<uint8_t>& packet);
    bool E1kReceive(const std::vector<uint8_t>& frame);
};


// самопроверка NAT: TCP до сервера на 127.0.0.1 через адрес шлюза
bool PcNatSelfTest();

// проверка интернета через NAT: DNS через 10.0.2.3 и HTTP-запрос (печатает шаги)
bool PcNatInternetTest(const char* host);
