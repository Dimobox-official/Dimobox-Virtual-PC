#pragma once

#include <stddef.h>
#include <stdint.h>
#include <functional>
#include <vector>

// Конец асинхронной линии PPP со стороны встроенного маршрутизатора.
class PcPpp
{
public:
    void Reset();
    void Start();
    void Receive(uint8_t byte);
    void SendIp(const uint8_t* ip, size_t length);
    bool IsOpen() const;

    std::function<void(const uint8_t*, size_t)> onIp;
    std::function<void(uint8_t)> onByte;

private:
    using Bytes = std::vector<uint8_t>;
    struct Negotiation
    {
        Bytes request;
        uint8_t id = 0, peerId = 0;
        bool sent = false, localAck = false, peerAck = false;
        bool Open() const { return localAck && peerAck; }
    };

    Negotiation lcp, ipcp;
    bool active = false, collecting = false;
    uint8_t nextId = 0;
    uint32_t rxMap = 0xFFFFFFFFu, txMap = 0xFFFFFFFFu;
    Bytes wire;

    void Frame(uint16_t protocol, const uint8_t* data, size_t length);
    void Control(uint16_t protocol, uint8_t code, uint8_t id, const Bytes& body);
    void Packet(uint16_t protocol, const uint8_t* data, size_t length);
    void Request(uint16_t protocol);
    void Configure(uint16_t protocol, uint8_t id, const uint8_t* options, size_t length);
};

bool PcPppSelfTest();
