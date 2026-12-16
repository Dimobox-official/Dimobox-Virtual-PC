#include "PcPpp.h"

#include <algorithm>
#include <array>

namespace
{
    using Bytes = std::vector<uint8_t>;
    constexpr uint16_t Lcp = 0xC021, Ipcp = 0x8021, Pap = 0xC023, Ipv4 = 0x0021;
    constexpr uint32_t Guest = 0x0A00020F, Gateway = 0x0A000202, Dns = 0x0A000203;
    constexpr size_t Mru = 1500;
    constexpr uint8_t Flag = 0x7E, PppEscape = 0x7D;

    uint16_t Read16(const uint8_t* p) { return uint16_t((p[0] << 8) | p[1]); }
    uint32_t Read32(const uint8_t* p) { return (uint32_t(Read16(p)) << 16) | Read16(p + 2); }
    void Add32(Bytes& dst, uint32_t v)
    {
        dst.insert(dst.end(), {uint8_t(v >> 24), uint8_t(v >> 16), uint8_t(v >> 8), uint8_t(v)});
    }

    // RFC 1662, FCS-16: младший бит и младший байт передаются первыми.
    uint16_t Fcs(uint16_t crc, uint8_t byte)
    {
        crc ^= byte;
        for (int i = 0; i < 8; ++i)
            crc = uint16_t((crc >> 1) ^ ((crc & 1) ? 0x8408 : 0));
        return crc;
    }

    size_t IpLength(const uint8_t* ip, size_t length)
    {
        if (!ip || length < 20 || (ip[0] >> 4) != 4) return 0;
        size_t header = (ip[0] & 15) * 4, total = Read16(ip + 2);
        return header >= 20 && total >= header && total <= length && total <= Mru ? total : 0;
    }
}

void PcPpp::Reset()
{
    active = collecting = false;
    nextId = 0;
    lcp = {};
    ipcp = {};
    rxMap = txMap = 0xFFFFFFFFu;
    std::fill(wire.begin(), wire.end(), 0);
    wire.clear();
}

void PcPpp::Start()
{
    Reset();
    active = true;
    Request(Lcp);
}

bool PcPpp::IsOpen() const { return active && lcp.Open() && ipcp.Open(); }

void PcPpp::Receive(uint8_t byte)
{
    if (!active) return;
    if (byte != Flag)
    {
        if (!collecting) return;
        if (wire.size() >= 2 * (Mru + 6))
        {
            std::fill(wire.begin(), wire.end(), 0);
            wire.clear();
            collecting = false;
        }
        else wire.push_back(byte);
        return;
    }
    collecting = true;
    if (wire.empty()) return;

    std::array<uint8_t, Mru + 6> frame;
    auto decode = [&](uint32_t map) -> size_t
    {
        size_t n = 0;
        bool escaped = false;
        uint16_t crc = 0xFFFF;
        for (uint8_t b : wire)
        {
            if (b < 32 && (map & (1u << b))) continue;
            if (escaped) { b ^= 0x20; escaped = false; }
            else if (b == PppEscape) { escaped = true; continue; }
            if (n == frame.size()) return 0;
            frame[n++] = b;
            crc = Fcs(crc, b);
        }
        return !escaped && n >= 4 && crc == 0xF0B8 ? n - 2 : 0;
    };

    size_t n = decode(rxMap);
    // Часть клиентов начинает передавать без ACCM ещё до Configure-Ack.
    if (!n && rxMap) n = decode(0);
    std::fill(wire.begin(), wire.end(), 0);
    wire.clear();
    if (n < 2) return;
    size_t at = frame[0] == 0xFF && frame[1] == 3 ? 2 : 0;
    if (at == n) return;
    uint16_t protocol = frame[at++];
    if (!(protocol & 1))
    {
        if (at == n) return;
        protocol = uint16_t((protocol << 8) | frame[at++]);
    }
    if ((protocol & 1) && n - at <= Mru) Packet(protocol, frame.data() + at, n - at);
}

void PcPpp::Frame(uint16_t protocol, const uint8_t* data, size_t length)
{
    if (!active || !onByte || length > Mru) return;
    const uint32_t map = protocol == Lcp ? 0xFFFFFFFFu : txMap;
    auto emit = [&](uint8_t b)
    {
        if (b == Flag || b == PppEscape || (b < 32 && (map & (1u << b))))
        {
            onByte(PppEscape);
            b ^= 0x20;
        }
        onByte(b);
    };
    uint16_t crc = 0xFFFF;
    auto send = [&](uint8_t b) { crc = Fcs(crc, b); emit(b); };
    onByte(Flag);
    send(0xFF); send(3);
    send(uint8_t(protocol >> 8)); send(uint8_t(protocol));
    for (size_t i = 0; i < length; ++i) send(data[i]);
    crc ^= 0xFFFF;
    emit(uint8_t(crc)); emit(uint8_t(crc >> 8));
    onByte(Flag);
}

void PcPpp::SendIp(const uint8_t* ip, size_t length)
{
    if (!IsOpen()) return;
    if (size_t n = IpLength(ip, length)) Frame(Ipv4, ip, n);
}

void PcPpp::Control(uint16_t protocol, uint8_t code, uint8_t id, const Bytes& body)
{
    size_t n = std::min(body.size(), Mru - 4) + 4;
    Bytes packet{code, id, uint8_t(n >> 8), uint8_t(n)};
    packet.insert(packet.end(), body.begin(), body.begin() + (n - 4));
    Frame(protocol, packet.data(), packet.size());
}

void PcPpp::Request(uint16_t protocol)
{
    auto& link = protocol == Lcp ? lcp : ipcp;
    if (!link.sent)
    {
        link.sent = true;
        link.id = ++nextId;
        // Без запроса имени и пароля. По PPP передаём только IPv4.
        if (protocol == Lcp) link.request = {2, 6, 0, 0, 0, 0};
        else { link.request = {3, 6}; Add32(link.request, Gateway); }
    }
    Control(protocol, 1, link.id, link.request);
}

void PcPpp::Configure(uint16_t protocol, uint8_t id, const uint8_t* options, size_t length)
{
    auto& link = protocol == Lcp ? lcp : ipcp;
    Bytes reject, nak;
    bool hasIp = false;
    uint32_t map = 0xFFFFFFFFu;
    for (size_t i = 0; i < length;)
    {
        const uint8_t* p = options + i;
        if (length - i < 2 || p[1] < 2 || p[1] > length - i) return;
        uint8_t type = p[0], n = p[1];
        i += n;
        if (protocol == Lcp)
        {
            if (type == 1 && n == 4)
            {
                if (Read16(p + 2) < Mru) nak.insert(nak.end(), {1, 4, 5, 0xDC});
                continue;
            }
            if (type == 2 && n == 6) { map = Read32(p + 2); continue; }
            if (type == 5 && n == 6) continue; // Magic-Number клиента
            if ((type == 7 || type == 8) && n == 2) continue; // PFC и ACFC
        }
        else if ((type == 3 || type == 129 || type == 131) && n == 6)
        {
            if (type == 3) hasIp = true;
            uint32_t value = type == 3 ? Guest : Dns;
            if (Read32(p + 2) != value)
            {
                nak.insert(nak.end(), {type, 6});
                Add32(nak, value);
            }
            continue;
        }
        else if (type == 1 && n == 10) // старый вариант IP-Addresses
        {
            hasIp = true;
            if (Read32(p + 2) != Guest || Read32(p + 6) != Gateway)
            {
                nak.insert(nak.end(), {1, 10});
                Add32(nak, Guest); Add32(nak, Gateway);
            }
            continue;
        }
        // В том числе VJ, WINS, callback и multilink. Возвращаем ровно
        // неподдерживаемые опции и не смешиваем Reject с Nak.
        reject.insert(reject.end(), p, p + n);
    }
    if (protocol == Ipcp && !hasIp)
    {
        nak.insert(nak.end(), {3, 6});
        Add32(nak, Guest);
    }
    if (link.Open() && link.peerId != id)
    {
        link = {};
        if (protocol == Lcp) { ipcp = {}; rxMap = txMap = 0xFFFFFFFFu; }
    }
    link.peerId = id;
    link.peerAck = reject.empty() && nak.empty();
    if (!reject.empty()) Control(protocol, 4, id, reject);
    else if (!nak.empty()) Control(protocol, 3, id, nak);
    else
    {
        if (protocol == Lcp) txMap = map;
        Control(protocol, 2, id, Bytes(options, options + length));
    }
    // Первый запрос иногда теряется, пока клиент переключает порт из
    // режима AT после CONNECT. Повторяем с прежним идентификатором.
    if (!link.localAck && (!link.sent || link.peerAck)) Request(protocol);
}

void PcPpp::Packet(uint16_t protocol, const uint8_t* data, size_t length)
{
    if (protocol != Lcp && !lcp.Open()) return;
    if (protocol == Ipv4)
    {
        if (IsOpen() && onIp)
            if (size_t n = IpLength(data, length)) onIp(data, n);
        return;
    }
    if (protocol != Lcp && protocol != Ipcp && protocol != Pap)
    {
        Bytes rejected{uint8_t(protocol >> 8), uint8_t(protocol)};
        rejected.insert(rejected.end(), data, data + std::min(length, Mru - 6));
        Control(Lcp, 8, ++nextId, rejected);
        return;
    }
    if (length < 4) return;
    size_t n = Read16(data + 2);
    if (n < 4 || n > length) return;
    uint8_t code = data[0], id = data[1];
    const uint8_t* body = data + 4;
    n -= 4;
    if (protocol == Pap)
    {
        // Клиент мог прислать PAP сам. Проверяем только длины, никаких
        // учётных записей, журналирования или передачи данных на хост.
        if (code == 1 && n >= 2 && size_t(body[0]) + 2 <= n &&
            size_t(body[0]) + 2 + body[1 + body[0]] == n)
            Control(Pap, 2, id, {0});
        return;
    }

    auto& link = protocol == Lcp ? lcp : ipcp;
    switch (code)
    {
    case 1:
        Configure(protocol, id, body, n);
        break;
    case 2:
        if (!link.sent || id != link.id || link.request.size() != n ||
            !std::equal(link.request.begin(), link.request.end(), body)) return;
        link.localAck = true;
        if (protocol == Lcp) rxMap = n ? Read32(body + 2) : 0xFFFFFFFFu;
        break;
    case 3:
    case 4:
        if (!link.sent || link.localAck || id != link.id || link.request.empty() ||
            n != link.request.size() || body[0] != link.request[0] || body[1] != n) return;
        if (code == 4 && !std::equal(link.request.begin(), link.request.end(), body)) return;
        // Клиент отклонил единственную предлагаемую опцию. Отступаем
        // к стандартным значениям, адрес маршрутизатора остаётся прежним.
        link.request.clear();
        link.id = ++nextId;
        Request(protocol);
        break;
    case 5:
        Control(protocol, 6, id, {});
        if (protocol == Lcp) Reset();
        else ipcp = {};
        return;
    case 9:
        if (protocol == Lcp && lcp.Open() && n >= 4)
        {
            Bytes echo(body, body + n);
            std::fill_n(echo.begin(), 4, 0); // свой Magic-Number не запрашиваем
            Control(Lcp, 10, id, echo);
        }
        return;
    case 6: case 7: case 8: case 10: case 11:
        return;
    default:
        Control(protocol, 7, ++nextId, Bytes(data, data + n + 4));
        return;
    }
    if (lcp.Open() && !ipcp.sent) Request(Ipcp);
}

// Проверка на уровне байтов линии. Без виртуальной машины и сетевых сокетов.
bool PcPppSelfTest()
{
    uint16_t check = 0xFFFF;
    for (uint8_t b : Bytes{'1','2','3','4','5','6','7','8','9'}) check = Fcs(check, b);
    if ((check ^ 0xFFFF) != 0x906E) return false;

    PcPpp link;
    Bytes tx, delivered;
    std::vector<Bytes> packets;
    bool escaped = false, valid = true;
    link.onIp = [&](const uint8_t* ip, size_t length) { delivered.assign(ip, ip + length); };
    link.onByte = [&](uint8_t b)
    {
        if (b == Flag)
        {
            if (tx.empty()) return;
            uint16_t crc = 0xFFFF;
            for (auto v : tx) crc = Fcs(crc, v);
            if (escaped || crc != 0xF0B8 || tx.size() < 6 || tx[0] != 0xFF || tx[1] != 3)
                valid = false;
            else packets.emplace_back(tx.begin() + 2, tx.end() - 2);
            tx.clear();
            escaped = false;
        }
        else if (escaped) { tx.push_back(b ^ 0x20); escaped = false; }
        else if (b == PppEscape) escaped = true;
        else tx.push_back(b);
    };
    auto inject = [&](Bytes payload, bool corrupt = false)
    {
        packets.clear();
        uint16_t crc = 0xFFFF;
        for (auto b : payload) crc = Fcs(crc, b);
        crc ^= 0xFFFF;
        payload.push_back(uint8_t(crc) ^ (corrupt ? 1 : 0));
        payload.push_back(uint8_t(crc >> 8));
        link.Receive(Flag);
        for (auto b : payload)
        {
            if (b < 32 || b == Flag || b == PppEscape)
            {
                link.Receive(PppEscape);
                b ^= 0x20;
            }
            link.Receive(b);
        }
        link.Receive(Flag);
    };
    auto send = [&](uint16_t protocol, uint8_t code, uint8_t id, const Bytes& body)
    {
        Bytes frame{0xFF, 3, uint8_t(protocol >> 8), uint8_t(protocol), code, id, 0, uint8_t(4 + body.size())};
        frame.insert(frame.end(), body.begin(), body.end());
        inject(frame);
    };
    auto reply = [&](uint16_t protocol, uint8_t code, uint8_t id, const Bytes& body)
    {
        return valid && !packets.empty() && packets[0].size() == body.size() + 6 &&
            Read16(packets[0].data()) == protocol && packets[0][2] == code && packets[0][3] == id &&
            Read16(packets[0].data() + 4) == body.size() + 4 &&
            std::equal(body.begin(), body.end(), packets[0].begin() + 6);
    };
    const Bytes ip{0x45,0,0,20,0x7D,0x7E,0,0,64,1,0,0,10,0,2,15,10,0,2,2};
    const Bytes accm{2,6,0,0,0,0};
    link.Start();
    link.SendIp(ip.data(), ip.size());
    if (packets.size() != 1 || !reply(Lcp,1,1,accm) || link.IsOpen()) return false;
    send(Lcp,2,2,accm); // не тот идентификатор
    if (!packets.empty()) return false;
    send(Lcp,1,8,{7,2,13,3,6});
    if (!reply(Lcp,4,8,{13,3,6})) return false;
    const Bytes client{1,4,5,0xDC,2,6,0,0,0,0,5,6,1,2,3,4,7,2,8,2};
    send(Lcp,1,9,client);
    if (!reply(Lcp,2,9,client)) return false;
    send(Lcp,2,1,accm);
    const Bytes gateway{3,6,10,0,2,2};
    if (!reply(Ipcp,1,2,gateway)) return false;
    send(Pap,1,10,{0,2});
    if (!packets.empty()) return false;
    send(Pap,1,11,{0,0});
    if (!reply(Pap,2,11,{0})) return false;
    send(Ipcp,2,2,gateway);
    send(Ipcp,1,12,{2,6,0,0x2D,15,1,3,6,0,0,0,0});
    if (!reply(Ipcp,4,12,{2,6,0,0x2D,15,1})) return false;
    send(Ipcp,1,13,{3,6,0,0,0,0,129,6,0,0,0,0,131,6,0,0,0,0});
    const Bytes addresses{3,6,10,0,2,15,129,6,10,0,2,3,131,6,10,0,2,3};
    if (!reply(Ipcp,3,13,addresses) || link.IsOpen()) return false;
    send(Ipcp,1,14,addresses);
    if (!reply(Ipcp,2,14,addresses) || !link.IsOpen()) return false;
    Bytes compressed{0x21};
    compressed.insert(compressed.end(), ip.begin(), ip.end());
    inject(compressed, true);
    if (!delivered.empty()) return false;
    inject(compressed);
    if (delivered != ip) return false;
    link.SendIp(ip.data(), ip.size());
    if (!valid || packets.size() != 1 || packets[0].size() != ip.size() + 2 ||
        Read16(packets[0].data()) != Ipv4 || !std::equal(ip.begin(),ip.end(),packets[0].begin()+2)) return false;
    send(Lcp,9,15,{1,2,3,4,0x7E});
    if (!reply(Lcp,10,15,{0,0,0,0,0x7E})) return false;
    send(Lcp,5,16,{});
    if (!reply(Lcp,6,16,{}) || link.IsOpen()) return false;
    packets.clear();
    link.Start();
    if (!reply(Lcp,1,1,accm)) return false;
    send(Lcp,4,1,accm);
    return reply(Lcp,1,2,{}) && !link.IsOpen();
}
