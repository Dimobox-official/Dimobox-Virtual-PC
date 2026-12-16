#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <windows.h>
#ifdef _WIN32
#include <icmpapi.h>
#elif defined(__ANDROID__)
#include <android/multinetwork.h>
#include <dlfcn.h>
#include <poll.h>
#endif

#include "PcNet.h"
#include "PcBios.h"
#include "PcMachine.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>

#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "iphlpapi.lib")


namespace
{

    const uint32_t NetGuest = 0x0A00020F;      // 10.0.2.15
    const uint32_t NetGateway = 0x0A000202;    // 10.0.2.2
    const uint32_t NetDns = 0x0A000203;        // 10.0.2.3
    const uint8_t GatewayMac[6] = { 0x52, 0x54, 0x00, 0x12, 0x35, 0x02 };

    uint32_t HostAddress(uint32_t dst, uint16_t port, uint32_t dns)
    {
        if (dst == NetDns && port == 53) return dns; // UDP и повтор усечённого ответа по TCP
        return dst == NetGateway ? 0x7F000001 : dst;
    }

    double NowMs()
    {
        using namespace std::chrono;

        return (double)duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count() / 1000.0;
    }

    uint16_t Be16(const uint8_t* p) { return (uint16_t)((p[0] << 8) | p[1]); }
    uint32_t Be32(const uint8_t* p) { return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]; }
    void Put16(uint8_t* p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
    void Put32(uint8_t* p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }

    uint32_t SumWords(const uint8_t* p, size_t n, uint32_t sum = 0)
    {
        for (size_t i = 0; i + 1 < n; i += 2)
        {
            sum += Be16(p + i);
        }

        if (n & 1)
        {
            sum += (uint32_t)p[n - 1] << 8;
        }

        return sum;
    }

    uint16_t Fold(uint32_t sum)
    {
        while (sum >> 16)
        {
            sum = (sum & 0xFFFF) + (sum >> 16);
        }

        return (uint16_t)~sum;
    }

    // контрольная сумма TCP/UDP с псевдозаголовком
    uint16_t L4Checksum(uint32_t src, uint32_t dst, uint8_t protocol, const uint8_t* data, size_t n)
    {
        uint8_t pseudo[12];

        Put32(pseudo, src);
        Put32(pseudo + 4, dst);
        pseudo[8] = 0;
        pseudo[9] = protocol;
        Put16(pseudo + 10, (uint16_t)n);

        return Fold(SumWords(data, n, SumWords(pseudo, 12)));
    }

    // журнал NAT для отладки сети (DIMOBOX_NATLOG=файл или «-» для stderr)
    FILE* NatLog()
    {
        static FILE* f = []() -> FILE*
        {
            char* v = nullptr;
            size_t length = 0;
            FILE* r = nullptr;

            _dupenv_s(&v, &length, "DIMOBOX_NATLOG");

            if (v && *v)
            {
                if (std::strcmp(v, "-") == 0)
                {
                    r = stderr;
                }
                else
                {
                    fopen_s(&r, v, "w");
                }
            }

            free(v);
            return r;
        }();

        return f;
    }

    uint64_t Key(uint32_t a, uint16_t ap, uint32_t b, uint16_t bp)
    {
        return ((uint64_t)a << 32) ^ ((uint64_t)ap << 48) ^ ((uint64_t)b << 16) ^ bp ^ ((uint64_t)b >> 3);
    }

}



// ============================================================
// NAT
// ============================================================

struct PcNat::Tcp
{
    SOCKET sock = INVALID_SOCKET;
    uint32_t guestIp = 0, hostIp = 0;
    uint16_t guestPort = 0, hostPort = 0;

    uint32_t guestNext = 0;         // ждём от гостя
    uint32_t ourSeq = 0;            // начало неподтверждённых данных к гостю
    uint32_t guestWindow = 8192;

    std::vector<uint8_t> unacked;   // отправлено гостю, ещё не подтверждено
    double lastSend = 0;

    bool inbound = false;
    double started = 0;
    bool connecting = true;
    bool established = false;
    bool hostClosed = false;
    bool finSent = false;
    bool guestClosed = false;
    bool dead = false;
    bool ready = true;
};


struct PcNat::Udp
{
    SOCKET sock = INVALID_SOCKET;
    uint32_t guestIp = 0, hostIp = 0;
    uint16_t guestPort = 0, hostPort = 0;
    uint32_t replyIp = 0;           // от кого отвечать гостю (10.0.2.3 для DNS)
    double lastUse = 0;
};


// ping гостя к адресу в интернете (Android/Linux: ping-сокет, ответ ждём в Poll)
struct PcNat::Ping
{
    SOCKET sock = INVALID_SOCKET;
    uint32_t guestIp = 0, hostIp = 0;
    uint16_t guestId = 0;
    double sent = 0;
};


// ответы ping от потоков IcmpSendEcho (Windows): поток может пережить PcNat, поэтому общий объект
struct PcNat::PingShared
{
    std::mutex lock;
    std::deque<std::pair<uint32_t, std::vector<uint8_t>>> replies;     // от кого, ICMP-сообщение
    std::atomic<int> running{ 0 };
};


struct PcNat::Forward
{
    SOCKET sock = INVALID_SOCKET;
    PcPortForward rule;
    ~Forward() { if (sock != INVALID_SOCKET) closesocket(sock); }
};
struct PcNat::Peer
{
    SOCKET listener = INVALID_SOCKET;
    sockaddr_in remote{};
    uint16_t guestPort = 0, proxyPort = 0;
    double lastUse = 0;
};

#ifdef __ANDROID__
// С Android 10 DNS через системный резолвер учитывает смену сети и Private DNS.
// Явный IPv4 из настроек ВМ и старые версии Android используют обычные сокеты.
struct PcNat::AndroidSockets
{
    struct Query
    {
        int fd;
        uint32_t guestIp;
        uint16_t guestPort;
        double started;
        std::vector<uint8_t> question;
    };
    std::vector<Query> queries;
    std::vector<pollfd> fds;
    void* lib = nullptr;
    int (*submit)(net_handle_t, const uint8_t*, size_t, uint32_t) = nullptr;
    int (*result)(int, int*, uint8_t*, size_t) = nullptr;
    void (*cancel)(int) = nullptr;

    explicit AndroidSockets(bool automatic)
    {
        if (!automatic) return;
        lib = dlopen("libandroid.so", RTLD_NOW | RTLD_LOCAL);
        if (!lib) return;
        submit = reinterpret_cast<decltype(submit)>(dlsym(lib, "android_res_nsend"));
        result = reinterpret_cast<decltype(result)>(dlsym(lib, "android_res_nresult"));
        cancel = reinterpret_cast<decltype(cancel)>(dlsym(lib, "android_res_cancel"));
        if (!result || !cancel) submit = nullptr;
    }

    ~AndroidSockets()
    {
        for (auto& q : queries) cancel(q.fd);
        if (lib) dlclose(lib);
    }

    static void DnsError(PcNat& nat, Query& q, bool truncated)
    {
        auto& msg = q.question;
        msg[2] |= truncated ? 0x82 : 0x80; // QR, TC
        msg[3] = (msg[3] & 0x10) | (truncated ? 0x80 : 0x82); // RA, SERVFAIL при ошибке
        nat.SendUdp(NetDns, 53, q.guestIp, q.guestPort, msg.data(), msg.size());
    }

    void Resolve(PcNat& nat, uint32_t src, uint16_t port, const uint8_t* data, size_t length)
    {
        if (length < 12 || length > 1472 || (data[2] & 0x80)) return;
        Query q{ -1, src, port, NowMs(), std::vector<uint8_t>(data, data + length) };
        if (queries.size() >= 64) { DnsError(nat, q, false); return; }
        queries.push_back(std::move(q));
        Query& pending = queries.back();
        pending.fd = submit(NETWORK_UNSPECIFIED, data, length, 0);
        if (pending.fd < 0)
        {
            DnsError(nat, pending, false);
            queries.pop_back();
        }
    }

    // Один неблокирующий poll для всех соединений ВМ. Включая дескрипторы
    // выше FD_SETSIZE, которые нельзя передавать в Android FD_SET.
    size_t Check(PcNat& nat, double now)
    {
        fds.clear();
        for (auto& q : queries) fds.push_back({ q.fd, POLLIN, 0 });
        for (auto& [key, c] : nat.tcp)
            fds.push_back({ c->sock, short(c->connecting ? POLLOUT : POLLIN), 0 });
        for (auto& [key, u] : nat.udp) fds.push_back({ u->sock, POLLIN, 0 });
        if (fds.empty()) return 0;
        if (poll(fds.data(), fds.size(), 0) < 0)
            for (auto& p : fds) p.revents = 0;

        size_t index = 0;
        for (auto it = queries.begin(); it != queries.end();)
        {
            Query& q = *it;
            if (fds[index++].revents & POLLIN)
            {
                uint8_t answer[8192];
                int rcode = 0;
                // nresult сам закрывает дескриптор, в том числе при ошибке.
                int n = result(q.fd, &rcode, answer, sizeof(answer));
                if (n >= 12 && n <= 1472)
                {
                    Put16(answer, Be16(q.question.data()));
                    nat.SendUdp(NetDns, 53, q.guestIp, q.guestPort, answer, (size_t)n);
                }
                else DnsError(nat, q, n > 1472 || n == -EMSGSIZE);
            }
            else if (fds[index - 1].revents || now - q.started >= 6000)
            {
                cancel(q.fd);
                DnsError(nat, q, false);
            }
            else { ++it; continue; }
            it = queries.erase(it);
        }
        for (auto& [key, c] : nat.tcp) c->ready = fds[index++].revents != 0;
        return index;
    }
};
#endif

void PcNat::Configure(const std::string& mode, const std::string& dns, const std::string& forwards,
    const std::string& bindAddress, const std::string& adapter)
{
    CloseConnections();
    pingShared = std::make_shared<PingShared>();
    networkError.clear();
    enabled = false;
    if (!PcValidateNetwork(mode,dns,bindAddress,forwards,adapter,networkError)) return;
    if (mode == "none") return;
    if (mode == "tap")
    {
        auto backend = std::make_unique<PcTap>();
        if (!backend->Open(adapter,networkError)) return;
        tap = std::move(backend); enabled = true; return;
    }
    dnsServer=hostDnsServer;
    if (!dns.empty()) PcParseIpv4(dns,dnsServer);
#ifdef __ANDROID__
    androidSockets = std::make_unique<AndroidSockets>(dns.empty());
#endif
    std::vector<PcPortForward> rules;
    if (!PcParsePortForwards(forwards,rules,networkError)) return;
    uint32_t bindIp=0; PcParseIpv4(bindAddress,bindIp);
    for (auto rule : rules)
    {
        auto f=std::make_unique<Forward>(); f->rule=rule;
        f->sock=socket(AF_INET,rule.udp?SOCK_DGRAM:SOCK_STREAM,rule.udp?IPPROTO_UDP:IPPROTO_TCP);
        sockaddr_in address{}; address.sin_family=AF_INET; address.sin_addr.s_addr=htonl(bindIp); address.sin_port=htons(rule.hostPort);
        if (f->sock==INVALID_SOCKET || ::bind(f->sock,(sockaddr*)&address,sizeof(address))!=0 || (!rule.udp && listen(f->sock,16)!=0))
        {
            networkError="Не удалось открыть порт "+std::to_string(rule.hostPort)+" (код "+std::to_string(WSAGetLastError())+")";
            listeners.clear(); return;
        }
        u_long nb=1; ioctlsocket(f->sock,FIONBIO,&nb); listeners.push_back(std::move(f));
    }
    enabled=true;
}

void PcNat::PollForward()
{
    double now=NowMs();
    forwardPeers.erase(std::remove_if(forwardPeers.begin(),forwardPeers.end(),[&](const auto& p) {return now-p->lastUse>60000;}),forwardPeers.end());
    for (auto& f : listeners)
    {
        for (int i=0;i<16;i++)
        {
            sockaddr_in remote{}; socklen_t length=sizeof(remote);
            if (!f->rule.udp)
            {
                SOCKET sock=accept(f->sock,(sockaddr*)&remote,&length);
                if (sock==INVALID_SOCKET) break;
                if (tcp.size()>=256) {closesocket(sock); continue;}
                u_long nb=1; ioctlsocket(sock,FIONBIO,&nb);
                auto c=std::make_unique<Tcp>();
                c->sock=sock; c->guestIp=NetGuest; c->guestPort=f->rule.guestPort; c->hostIp=NetGateway;
                do {c->hostPort=nextForwardPort++; if(nextForwardPort<32768)nextForwardPort=32768;} while(tcp.count(Key(c->guestIp,c->guestPort,c->hostIp,c->hostPort)));
                c->inbound=true; c->connecting=false; c->started=now; c->ourSeq=(uint32_t)now ^ 0x58312345u;
                SendTcp(*c,0x02,nullptr,0); c->lastSend=now;
                auto key=Key(c->guestIp,c->guestPort,c->hostIp,c->hostPort); tcp.emplace(key,std::move(c));
            }
            else
            {
                uint8_t bytes[2048]; int count=recvfrom(f->sock,(char*)bytes,sizeof(bytes),0,(sockaddr*)&remote,&length);
                if (count<0) break;
                Peer* peer=nullptr;
                for (auto& p:forwardPeers) if (p->listener==f->sock && p->remote.sin_addr.s_addr==remote.sin_addr.s_addr && p->remote.sin_port==remote.sin_port) {peer=p.get();break;}
                if (!peer)
                {
                    if(forwardPeers.size()>=256)continue;
                    auto p=std::make_unique<Peer>(); p->listener=f->sock; p->remote=remote; p->guestPort=f->rule.guestPort;
                    bool used=false;
                    do {p->proxyPort=nextForwardPort++;if(nextForwardPort<32768)nextForwardPort=32768; used=false;for(auto& q:forwardPeers)if(q->proxyPort==p->proxyPort)used=true;}while(used);
                    peer=p.get(); forwardPeers.push_back(std::move(p));
                }
                peer->lastUse=now; SendUdp(NetGateway,peer->proxyPort,NetGuest,peer->guestPort,bytes,count);
            }
        }
    }
}

PcNat::PcNat()
{
    WSADATA data;

    winsock = WSAStartup(MAKEWORD(2, 2), &data) == 0;

    // DNS-сервер хоста
    ULONG size = 0;

    GetNetworkParams(nullptr, &size);

    std::vector<uint8_t> buffer(size ? size : sizeof(FIXED_INFO));

    if (GetNetworkParams((FIXED_INFO*)buffer.data(), &size) == ERROR_SUCCESS)
    {
        FIXED_INFO* info = (FIXED_INFO*)buffer.data();

        IN_ADDR a;

        if (inet_pton(AF_INET, info->DnsServerList.IpAddress.String, &a) == 1)
        {
            dnsServer = ntohl(a.s_addr);
        }
    }

    if (!dnsServer)
    {
        dnsServer = 0x08080808;     // 8.8.8.8
    }

    hostDnsServer=dnsServer;
    pingShared = std::make_shared<PingShared>();
#ifdef __ANDROID__
    androidSockets = std::make_unique<AndroidSockets>(true);
#endif
}


void PcNat::CloseConnections()
{
    listeners.clear(); forwardPeers.clear(); tap.reset();
#ifdef __ANDROID__
    androidSockets.reset();
#endif
    for (auto& t : tcp)
    {
        if (t.second->sock != INVALID_SOCKET)
        {
            closesocket(t.second->sock);
        }
    }

    for (auto& u : udp)
    {
        if (u.second->sock != INVALID_SOCKET)
        {
            closesocket(u.second->sock);
        }
    }

    for (auto& p : pings)
    {
        closesocket(p->sock);
    }
    tcp.clear();
    udp.clear();
    pings.clear();
    incoming.clear();
}


PcNat::~PcNat()
{
    CloseConnections();
    if (winsock)
    {
        WSACleanup();
    }
}


void PcNat::Send(const uint8_t* frame, size_t length)
{
    if (!enabled) return;
    if (tap) { tap->Send(frame,length); return; }
    if (length < 14)
    {
        return;
    }

    uint16_t type = Be16(frame + 12);

    if (type == 0x0806)
    {
        Arp(frame, length);
    }
    else if (type == 0x0800)
    {
        Ip(frame + 14, length - 14);
    }
}


void PcNat::Arp(const uint8_t* frame, size_t length)
{
    if (length < 42 || Be16(frame + 20) != 1)
    {
        return;
    }

    uint32_t target = Be32(frame + 38);

    // всё в подсети, кроме самого гостя, — это «шлюз»
    if ((target & 0xFFFFFF00) != 0x0A000200 || target == NetGuest)
    {
        return;
    }

    std::vector<uint8_t> r(42, 0);

    std::memcpy(r.data(), frame + 6, 6);
    std::memcpy(r.data() + 6, GatewayMac, 6);
    Put16(r.data() + 12, 0x0806);
    Put16(r.data() + 14, 1);
    Put16(r.data() + 16, 0x0800);
    r[18] = 6;
    r[19] = 4;
    Put16(r.data() + 20, 2);
    std::memcpy(r.data() + 22, GatewayMac, 6);
    Put32(r.data() + 28, target);
    std::memcpy(r.data() + 32, frame + 22, 10);

    incoming.push_back(std::move(r));
}


void PcNat::SendIp(uint8_t protocol, uint32_t src, uint32_t dst, const std::vector<uint8_t>& payload)
{
    std::vector<uint8_t> f(14 + 20 + payload.size(), 0);

    std::memcpy(f.data(), guestMac, 6);
    std::memcpy(f.data() + 6, GatewayMac, 6);
    Put16(f.data() + 12, 0x0800);

    uint8_t* ip = f.data() + 14;

    ip[0] = 0x45;
    Put16(ip + 2, (uint16_t)(20 + payload.size()));
    Put16(ip + 4, ipId++);
    ip[8] = 64;
    ip[9] = protocol;
    Put32(ip + 12, src);
    Put32(ip + 16, dst);
    Put16(ip + 10, Fold(SumWords(ip, 20)));

    std::memcpy(ip + 20, payload.data(), payload.size());

    incoming.push_back(std::move(f));
}


void PcNat::SendUdp(uint32_t src, uint16_t sport, uint32_t dst, uint16_t dport, const uint8_t* data, size_t length)
{
    std::vector<uint8_t> u(8 + length, 0);

    Put16(u.data(), sport);
    Put16(u.data() + 2, dport);
    Put16(u.data() + 4, (uint16_t)u.size());
    std::memcpy(u.data() + 8, data, length);

    uint16_t sum = L4Checksum(src, dst, 17, u.data(), u.size());

    Put16(u.data() + 6, sum ? sum : 0xFFFF);

    SendIp(17, src, dst, u);
}


void PcNat::Ip(const uint8_t* p, size_t length)
{
    if (length < 20 || (p[0] >> 4) != 4)
    {
        return;
    }

    size_t header = (size_t)(p[0] & 15) * 4;
    size_t total = std::min<size_t>(Be16(p + 2), length);

    if (total < header)
    {
        return;
    }

    uint32_t src = Be32(p + 12);
    uint32_t dst = Be32(p + 16);
    const uint8_t* data = p + header;
    size_t n = total - header;

    switch (p[9])
    {
    case 1:
        Icmp(src, dst, data, n);
        return;

    case 17:
    {
        if (n < 8)
        {
            return;
        }

        uint16_t sport = Be16(data), dport = Be16(data + 2);

        if (dport == 67)
        {
            Dhcp(data + 8, n - 8);
            return;
        }

        UdpOut(src, sport, dst, dport, data + 8, n - 8);
        return;
    }

    case 6:
        TcpIn(src, dst, data, n);
        return;

    default:
        return;
    }
}


void PcNat::Icmp(uint32_t src, uint32_t dst, const uint8_t* data, size_t length)
{
    if (length < 8 || data[0] != 8)
    {
        return;
    }

    // эхо-запрос к шлюзу или DNS: отвечаем сами
    if (dst == NetGateway || dst == NetDns)
    {
        std::vector<uint8_t> r(data, data + length);

        r[0] = 0;
        r[2] = r[3] = 0;
        Put16(r.data() + 2, Fold(SumWords(r.data(), r.size())));

        SendIp(1, dst, src, r);
        return;
    }

    // остальные адреса подсети 10.0.2.x и широковещательные — некому отвечать
    if ((dst & 0xFFFFFF00) == 0x0A000200 || (dst >> 28) >= 14 || !winsock)
    {
        return;
    }

#ifdef _WIN32
    // Windows: обычному процессу ICMP доступен только через IcmpSendEcho (блокирующий) — в отдельном потоке
    if (pingShared->running >= 16)
    {
        return;
    }

    pingShared->running++;

    std::shared_ptr<PingShared> shared = pingShared;
    std::vector<uint8_t> echo(data, data + length);

    std::thread([shared, dst, echo]()
    {
        HANDLE h = IcmpCreateFile();

        if (h != INVALID_HANDLE_VALUE)
        {
            WORD size = (WORD)std::min<size_t>(echo.size() - 8, 1472);
            std::vector<uint8_t> out(sizeof(ICMP_ECHO_REPLY) + size + 8 + 64);
            IP_OPTION_INFORMATION options{};

            options.Ttl = 64;

            DWORD count = IcmpSendEcho(h, htonl(dst), (LPVOID)(echo.data() + 8), size, &options, out.data(), (DWORD)out.size(), 3000);

            ICMP_ECHO_REPLY* reply = (ICMP_ECHO_REPLY*)out.data();

            if (count > 0 && reply->Status == IP_SUCCESS)
            {
                // ответ гостю: тот же идентификатор, номер и данные
                std::vector<uint8_t> r(echo.begin(), echo.begin() + 8 + size);

                r[0] = 0;
                r[1] = 0;
                r[2] = r[3] = 0;
                Put16(r.data() + 2, Fold(SumWords(r.data(), r.size())));

                std::lock_guard<std::mutex> guard(shared->lock);
                shared->replies.push_back({ dst, std::move(r) });
            }

            IcmpCloseHandle(h);
        }

        shared->running--;
    }).detach();
#else
    // Android/Linux: ping-сокет (SOCK_DGRAM + IPPROTO_ICMP) работает без root; ядро ставит свой идентификатор
    if (pings.size() >= 32)
    {
        return;
    }

    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_ICMP);

    if (s == INVALID_SOCKET)
    {
        if (FILE* f = NatLog())
        {
            std::fprintf(f, "nat: ping socket failed, errno %d\n", errno);
            std::fflush(f);
        }

        return;
    }

    u_long nb = 1;

    ioctlsocket(s, FIONBIO, &nb);

    sockaddr_in to{};

    to.sin_family = AF_INET;
    to.sin_addr.s_addr = htonl(dst);

    if (sendto(s, (const char*)data, (int)length, 0, (sockaddr*)&to, sizeof(to)) < 0)
    {
        closesocket(s);
        return;
    }

    auto p = std::make_unique<Ping>();

    p->sock = s;
    p->guestIp = src;
    p->hostIp = dst;
    p->guestId = Be16(data + 4);
    p->sent = NowMs();

    pings.push_back(std::move(p));
#endif
}


void PcNat::PollPing()
{
    // ответы потоков IcmpSendEcho
    {
        std::lock_guard<std::mutex> guard(pingShared->lock);

        while (!pingShared->replies.empty())
        {
            SendIp(1, pingShared->replies.front().first, NetGuest, pingShared->replies.front().second);
            pingShared->replies.pop_front();
        }
    }

    double now = NowMs();

    for (auto it = pings.begin(); it != pings.end();)
    {
        Ping& p = **it;
        uint8_t buffer[2048];

        int got = (int)recv(p.sock, (char*)buffer, sizeof(buffer), 0);

        if (got >= 8 && buffer[0] == 0)
        {
            // вернуть идентификатор гостя и пересчитать сумму
            std::vector<uint8_t> r(buffer, buffer + got);

            Put16(r.data() + 4, p.guestId);
            r[2] = r[3] = 0;
            Put16(r.data() + 2, Fold(SumWords(r.data(), r.size())));

            SendIp(1, p.hostIp, p.guestIp, r);
        }
        else if (got < 0 && WSAGetLastError() == WSAEWOULDBLOCK && now - p.sent < 4000)
        {
            ++it;
            continue;
        }

        closesocket(p.sock);
        it = pings.erase(it);
    }
}


void PcNat::Dhcp(const uint8_t* d, size_t length)
{
    if (length < 240 || d[0] != 1)
    {
        return;
    }

    // тип сообщения в опциях
    int type = 0;

    for (size_t i = 240; i + 1 < length && d[i] != 255;)
    {
        if (d[i] == 0)
        {
            i++;
            continue;
        }

        if (d[i] == 53 && i + 2 < length)
        {
            type = d[i + 2];
        }

        i += 2 + d[i + 1];
    }

    if (FILE* f = NatLog())
    {
        std::fprintf(f, "nat: DHCP type %d from guest\n", type);
        std::fflush(f);
    }

    if (type != 1 && type != 3)
    {
        return;
    }

    std::vector<uint8_t> r(300, 0);

    r[0] = 2;
    r[1] = 1;
    r[2] = 6;
    std::memcpy(r.data() + 4, d + 4, 4);            // xid
    Put32(r.data() + 16, NetGuest);                 // yiaddr
    Put32(r.data() + 20, NetGateway);               // siaddr
    std::memcpy(r.data() + 28, d + 28, 16);         // chaddr
    Put32(r.data() + 236, 0x63825363);

    uint8_t* o = r.data() + 240;

    auto opt = [&](uint8_t code, std::initializer_list<uint8_t> value)
    {
        *o++ = code;
        *o++ = (uint8_t)value.size();

        for (uint8_t v : value)
        {
            *o++ = v;
        }
    };

    opt(53, { (uint8_t)(type == 1 ? 2 : 5) });      // OFFER или ACK
    opt(54, { 10, 0, 2, 2 });
    opt(51, { 0, 1, 0x51, 0x80 });                  // аренда 1 день
    opt(1, { 255, 255, 255, 0 });
    opt(3, { 10, 0, 2, 2 });
    opt(6, { 10, 0, 2, 3 });
    *o++ = 255;

    // флаг broadcast клиента (Windows XP): ответ — на широковещательный MAC (RFC 2131), флаги — обратно
    r[10] = d[10];
    r[11] = d[11];

    SendUdp(NetGateway, 67, 0xFFFFFFFF, 68, r.data(), r.size());

    if ((d[10] & 0x80) && !incoming.empty())
    {
        std::memset(incoming.back().data(), 0xFF, 6);
    }
}


void PcNat::UdpOut(uint32_t src, uint16_t sport, uint32_t dst, uint16_t dport, const uint8_t* data, size_t length)
{
    if (dst==NetGateway && src==NetGuest)
    {
        for(auto& p:forwardPeers) if(p->proxyPort==dport && p->guestPort==sport)
        {
            sendto(p->listener,(const char*)data,(int)length,0,(sockaddr*)&p->remote,sizeof(p->remote)); p->lastUse=NowMs(); return;
        }
    }

    if (!winsock)
    {
        return;
    }

#ifdef __ANDROID__
    if (dst == NetDns && dport == 53 && androidSockets->submit)
    {
        androidSockets->Resolve(*this, src, sport, data, length);
        return;
    }
#endif
    uint32_t realDst = HostAddress(dst, dport, dnsServer);

    uint64_t key = Key(src, sport, dst, dport);

    auto it = udp.find(key);

    if (it == udp.end())
    {
        auto u = std::make_unique<Udp>();

        u->sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);

        if (u->sock == INVALID_SOCKET)
        {
            return;
        }

        u_long nb = 1;

        ioctlsocket(u->sock, FIONBIO, &nb);

        u->guestIp = src;
        u->guestPort = sport;
        u->hostIp = realDst;
        u->hostPort = dport;
        u->replyIp = dst;

        it = udp.emplace(key, std::move(u)).first;
    }

    Udp& u = *it->second;

    sockaddr_in to{};

    to.sin_family = AF_INET;
    to.sin_addr.s_addr = htonl(realDst);
    to.sin_port = htons(dport);

    int sent = (int)sendto(u.sock, (const char*)data, (int)length, 0, (sockaddr*)&to, sizeof(to));

    if (FILE* f = NatLog())
    {
        std::fprintf(f, "nat: UDP %u -> %u.%u.%u.%u:%u, %zu bytes, sendto=%d errno=%d\n", sport,
            realDst >> 24, (realDst >> 16) & 255, (realDst >> 8) & 255, realDst & 255, dport, length, sent, sent < 0 ? WSAGetLastError() : 0);
        std::fflush(f);
    }

    u.lastUse = NowMs();
}


void PcNat::SendTcp(Tcp& c, uint8_t flags, const uint8_t* data, size_t length)
{
    std::vector<uint8_t> s(20 + length, 0);

    Put16(s.data(), c.hostPort);
    Put16(s.data() + 2, c.guestPort);
    Put32(s.data() + 4, c.ourSeq + (uint32_t)c.unacked.size() - (data ? (uint32_t)length : 0));
    Put32(s.data() + 8, c.guestNext);
    s[12] = 5 << 4;
    s[13] = flags;
    Put16(s.data() + 14, 65535);

    if (length)
    {
        std::memcpy(s.data() + 20, data, length);
    }

    Put16(s.data() + 16, L4Checksum(c.hostIp, c.guestIp, 6, s.data(), s.size()));

    SendIp(6, c.hostIp, c.guestIp, s);
}


void PcNat::TcpIn(uint32_t src, uint32_t dst, const uint8_t* t, size_t n)
{
    if (n < 20 || !winsock)
    {
        return;
    }

    uint16_t sport = Be16(t), dport = Be16(t + 2);
    uint32_t seq = Be32(t + 4), ack = Be32(t + 8);
    size_t header = (size_t)(t[12] >> 4) * 4;
    uint8_t flags = t[13];
    uint16_t window = Be16(t + 14);

    if (header < 20 || header > n)
    {
        return;
    }

    const uint8_t* data = t + header;
    size_t length = n - header;

    uint64_t key = Key(src, sport, dst, dport);

    auto it = tcp.find(key);

    // новое соединение: SYN
    if (it == tcp.end())
    {
        if (!(flags & 0x02) || (flags & 0x10))
        {
            if (!(flags & 0x04))
            {
                // чужой сегмент: RST
                Tcp tmp;

                tmp.guestIp = src; tmp.guestPort = sport; tmp.hostIp = dst; tmp.hostPort = dport;
                tmp.ourSeq = ack;
                tmp.guestNext = seq + (uint32_t)length + ((flags & 0x03) ? 1 : 0);
                SendTcp(tmp, 0x14, nullptr, 0);
            }

            return;
        }

        auto c = std::make_unique<Tcp>();

        c->guestIp = src;
        c->guestPort = sport;
        c->hostIp = dst;
        c->hostPort = dport;
        c->guestNext = seq + 1;
        c->ourSeq = 0x12345678u ^ (uint32_t)(key);
        c->guestWindow = window;

        uint32_t realDst = HostAddress(dst, dport, dnsServer);

        c->sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);

        if (c->sock == INVALID_SOCKET)
        {
            return;
        }

        u_long nb = 1;

        ioctlsocket(c->sock, FIONBIO, &nb);

        sockaddr_in to{};

        to.sin_family = AF_INET;
        to.sin_addr.s_addr = htonl(realDst);
        to.sin_port = htons(dport);

        if (connect(c->sock, (sockaddr*)&to, sizeof(to)) == SOCKET_ERROR)
        {
            int error = WSAGetLastError();
            if (error != WSAEWOULDBLOCK && error != WSAEINPROGRESS)
            {
                closesocket(c->sock);
                c->ourSeq = 0;
                SendTcp(*c, 0x14, nullptr, 0);
                return;
            }
        }

        if (FILE* f = NatLog())
        {
            std::fprintf(f, "nat: TCP SYN %u -> %u.%u.%u.%u:%u\n", sport, realDst >> 24, (realDst >> 16) & 255, (realDst >> 8) & 255, realDst & 255, dport);
            std::fflush(f);
        }

        tcp.emplace(key, std::move(c));
        return;
    }

    Tcp& c = *it->second;

    c.guestWindow = window;

    if (flags & 0x04)
    {
        c.dead = true;      // RST от гостя
        return;
    }

    if (c.inbound && !c.established)
    {
        if ((flags & 0x12)==0x12 && ack==c.ourSeq+1)
        {
            c.guestNext=seq+1; c.ourSeq++; c.established=true; SendTcp(c,0x10,nullptr,0);
        }
        return;
    }
    // подтверждение наших данных
    if (flags & 0x10)
    {
        uint32_t acked = ack - c.ourSeq;

        if (c.established && acked <= c.unacked.size())
        {
            c.unacked.erase(c.unacked.begin(), c.unacked.begin() + acked);
            c.ourSeq = ack;
        }
    }

    // данные по порядку — хосту
    if (length && seq == c.guestNext && c.established)
    {
#ifdef MSG_NOSIGNAL
        int sent = send(c.sock, (const char*)data, (int)length, MSG_NOSIGNAL);    // без SIGPIPE на закрытом сокете
#else
        int sent = send(c.sock, (const char*)data, (int)length, 0);
#endif
        // Подтверждаем только принятые сокетом байты: гость повторит остаток при заполнении буфера.
        if (sent > 0) c.guestNext += (uint32_t)sent;
        else if (sent < 0 && WSAGetLastError() != WSAEWOULDBLOCK)
        { c.dead = true; SendTcp(c, 0x14, nullptr, 0); return; }
        SendTcp(c, 0x10, nullptr, 0);
    }
    else if (length)
    {
        SendTcp(c, 0x10, nullptr, 0);     // повтор или вне порядка: подтвердить ожидаемое
    }

    if ((flags & 0x01) && seq + (uint32_t)length == c.guestNext && !c.guestClosed)
    {
        c.guestClosed = true;
        c.guestNext++;
        shutdown(c.sock, SD_SEND);
        SendTcp(c, 0x10, nullptr, 0);
    }
}


void PcNat::PollTcp(Tcp& c)
{
    if (c.dead) return;
    if(c.inbound && !c.established)
    {
        if(NowMs()-c.started>10000) {c.dead=true;return;}
        if(NowMs()-c.lastSend>1000) {SendTcp(c,0x02,nullptr,0);c.lastSend=NowMs();}
        return;
    }
    if (c.connecting)
    {
#ifdef __ANDROID__
        if (!c.ready) return;
        bool failed = false;
#else
        fd_set w, e;

        FD_ZERO(&w);
        FD_ZERO(&e);
        FD_SET(c.sock, &w);
        FD_SET(c.sock, &e);

        timeval zero{};

        // первый аргумент: на Windows не важен, на Android/Linux без него select не смотрит сокет
        if (select((int)c.sock + 1, nullptr, &w, &e, &zero) <= 0)
        {
            return;
        }
        bool failed = FD_ISSET(c.sock, &e) != 0;
#endif

        // ошибка соединения: Windows ставит сокет в e, POSIX — в w с SO_ERROR
        int soError = 0;
        socklen_t soLength = sizeof(soError);

        if (getsockopt(c.sock, SOL_SOCKET, SO_ERROR, (char*)&soError, &soLength) != 0) failed = true;

        if (FILE* f = NatLog())
        {
            std::fprintf(f, "nat: TCP %u connect %s (SO_ERROR %d)\n", c.guestPort, soError ? "failed" : "ok", soError);
            std::fflush(f);
        }

        if (failed || soError != 0)
        {
            // не удалось: RST
            c.ourSeq = 0;
            SendTcp(c, 0x14, nullptr, 0);
            c.dead = true;
            return;
        }

        // SYN-ACK
        c.connecting = false;
        c.established = true;

        SendTcp(c, 0x12, nullptr, 0);
        c.ourSeq++;
        return;
    }

    // данные хоста — гостю, пока гость готов принять
    while (c.ready && !c.hostClosed && c.unacked.size() < std::min<uint32_t>(c.guestWindow, 32768))
    {
        uint8_t buffer[1460];

        int room = (int)std::min<size_t>(sizeof(buffer), std::min<uint32_t>(c.guestWindow, 32768) - c.unacked.size());
        int got = recv(c.sock, (char*)buffer, room, 0);

        if (got > 0)
        {
            c.unacked.insert(c.unacked.end(), buffer, buffer + got);
            SendTcp(c, 0x18, buffer, (size_t)got);
            c.lastSend = NowMs();
            continue;
        }

        if (got == 0)
        {
            c.hostClosed = true;

            if (FILE* f = NatLog())
            {
                std::fprintf(f, "nat: TCP %u closed by server\n", c.guestPort);
                std::fflush(f);
            }
        }
        else if (WSAGetLastError() != WSAEWOULDBLOCK)
        {
            c.hostClosed = true;
        }

        break;
    }

    // хост закрыл и всё подтверждено: FIN
    if (c.hostClosed && !c.finSent && c.unacked.empty())
    {
        SendTcp(c, 0x11, nullptr, 0);
        c.ourSeq++;
        c.finSent = true;
    }

    // повтор неподтверждённых данных через 1 с (гость мог потерять кадр)
    if (!c.unacked.empty() && NowMs() - c.lastSend > 1000)
    {
        size_t n = std::min<size_t>(1460, c.unacked.size());
        std::vector<uint8_t> chunk(c.unacked.begin(), c.unacked.begin() + n);
        std::vector<uint8_t> saved = c.unacked;

        // заголовок берёт seq = ourSeq + unacked - length: временно оставляем только этот кусок
        c.unacked = chunk;
        SendTcp(c, 0x18, chunk.data(), chunk.size());
        c.unacked = saved;
        c.lastSend = NowMs();
    }

    if (c.finSent && c.guestClosed)
    {
        c.dead = true;
    }
}


void PcNat::Poll()
{
    if (!enabled) return;
    if (tap) {tap->Poll(incoming);return;}
    if (!listeners.empty()) PollForward();
    if (!winsock)
    {
        return;
    }

#ifdef _WIN32
    PollPing();
#else
    if (!pings.empty()) PollPing();
#endif

#ifdef __ANDROID__
    if (tcp.empty() && udp.empty() && androidSockets->queries.empty()) return;
    size_t udpIndex = androidSockets->Check(*this, NowMs());
#endif

    for (auto it = tcp.begin(); it != tcp.end();)
    {
        PollTcp(*it->second);

        if (it->second->dead)
        {
            closesocket(it->second->sock);
            it = tcp.erase(it);
        }
        else
        {
            ++it;
        }
    }

    if (udp.empty()) return;
    double now = NowMs();

    for (auto it = udp.begin(); it != udp.end();)
    {
        Udp& u = *it->second;

        uint8_t buffer[2048];
        sockaddr_in from{};
        socklen_t fromLength = sizeof(from);

        int got;
#ifdef __ANDROID__
        bool ready = androidSockets->fds[udpIndex++].revents != 0;
#else
        bool ready = true;
#endif

        while (ready && (got = recvfrom(u.sock, (char*)buffer, sizeof(buffer), 0, (sockaddr*)&from, &fromLength)) > 0)
        {
            SendUdp(u.replyIp, ntohs(from.sin_port), u.guestIp, u.guestPort, buffer, (size_t)got);
            u.lastUse = now;

            if (FILE* f = NatLog())
            {
                std::fprintf(f, "nat: UDP reply to guest port %u, %d bytes\n", u.guestPort, got);
                std::fflush(f);
            }
        }

        if (now - u.lastUse > 60000)
        {
            closesocket(u.sock);
            it = udp.erase(it);
        }
        else
        {
            ++it;
        }
    }
}



// ============================================================
// NE2000 (DP8390)
// ============================================================

void PcNe2000::Reset()
{
    RtlReset();
    E1kReset();

    std::memset(memory, 0, sizeof(memory));

    // PROM: MAC-адрес, каждый байт дважды (16-битный режим), признак 57h 57h — NE2000
    for (int i = 0; i < 6; i++)
    {
        memory[i * 2] = nat.guestMac[i];
        memory[i * 2 + 1] = nat.guestMac[i];
    }

    memory[28] = memory[29] = memory[30] = memory[31] = 0x57;

    cr = 0x21;
    isr = 0x80;
    imr = 0;
    pstart = 0x40;
    pstop = 0x80;
    bnry = 0x40;
    curr = 0x41;
    dcr = 0;
    rcr = 0;
    tcr = 0;
}


void PcNe2000::UpdateIrq()
{
    if (isr & imr & 0x7F)
    {
        m.RaiseIrq(Irq);
    }
}


uint8_t PcNe2000::RemoteRead()
{
    uint8_t v = rsar < sizeof(memory) ? memory[rsar] : 0xFF;

    rsar++;

    if (rsar >= (uint16_t)(pstop << 8) && rsar > 0x20)
    {
        rsar = (uint16_t)(pstart << 8);
    }

    if (rbcr && --rbcr == 0)
    {
        isr |= 0x40;        // удалённый DMA завершён
        UpdateIrq();
    }

    return v;
}


void PcNe2000::RemoteWrite(uint8_t v)
{
    if (rsar >= 0x4000 && rsar < sizeof(memory))
    {
        memory[rsar] = v;
    }

    rsar++;

    if (rbcr && --rbcr == 0)
    {
        isr |= 0x40;
        UpdateIrq();
    }
}


uint8_t PcNe2000::ReadReg(int reg)
{
    int page = cr >> 6;

    if (reg == 0)
    {
        return cr;
    }

    if (page == 0)
    {
        switch (reg)
        {
        case 0x03: return bnry;
        case 0x04: return tsr;
        case 0x07: return isr;
        case 0x08: return (uint8_t)rsar;
        case 0x09: return (uint8_t)(rsar >> 8);
        case 0x0A: return 0x50;         // RTL8029: «P»
        case 0x0B: return 0x43;         // «C»
        case 0x0C: return rsr;
        default: return 0;
        }
    }

    if (page == 1)
    {
        if (reg >= 1 && reg <= 6)
        {
            return nat.guestMac[reg - 1];
        }

        if (reg == 7)
        {
            return curr;
        }

        return mar[(reg - 8) & 7];
    }

    switch (reg)
    {
    case 0x01: return pstart;
    case 0x02: return pstop;
    case 0x04: return tpsr;
    case 0x0C: return rcr;
    case 0x0D: return tcr;
    case 0x0E: return dcr;
    case 0x0F: return imr;
    default: return 0;
    }
}


void PcNe2000::WriteReg(int reg, uint8_t v)
{
    if (reg == 0)
    {
        cr = (uint8_t)((v & ~0x04) | (cr & 0x04));

        if (v & 0x01)
        {
            isr |= 0x80;        // стоп: RST
        }

        if (v & 0x02)
        {
            isr &= ~0x80;
        }

        if ((v & 0x04) && (v & 0x02))
        {
            Transmit();
        }

        // удалённый DMA «отправить пакет» (RD = 011): адрес из BNRY
        if (((v >> 3) & 7) == 3)
        {
            rsar = (uint16_t)(bnry << 8);
        }

        return;
    }

    int page = cr >> 6;

    if (page == 0)
    {
        switch (reg)
        {
        case 0x01: pstart = v; return;
        case 0x02: pstop = v; return;
        case 0x03: bnry = v; return;
        case 0x04: tpsr = v; return;
        case 0x05: tbcr = (uint16_t)((tbcr & 0xFF00) | v); return;
        case 0x06: tbcr = (uint16_t)((tbcr & 0x00FF) | (v << 8)); return;
        case 0x07: isr &= ~(v & 0x7F); UpdateIrq(); return;
        case 0x08: rsar = (uint16_t)((rsar & 0xFF00) | v); return;
        case 0x09: rsar = (uint16_t)((rsar & 0x00FF) | (v << 8)); return;
        case 0x0A: rbcr = (uint16_t)((rbcr & 0xFF00) | v); return;
        case 0x0B: rbcr = (uint16_t)((rbcr & 0x00FF) | (v << 8)); return;
        case 0x0C: rcr = v; return;
        case 0x0D: tcr = v; return;
        case 0x0E: dcr = v; return;
        case 0x0F: imr = v; UpdateIrq(); return;
        default: return;
        }
    }

    if (page == 1)
    {
        if (reg >= 1 && reg <= 6)
        {
            nat.guestMac[reg - 1] = v;
        }
        else if (reg == 7)
        {
            curr = v;
        }
        else
        {
            mar[(reg - 8) & 7] = v;
        }
    }
}


uint32_t PcNe2000::Read(uint16_t port, int bytes)
{
    if (model == 2)
    {
        return E1kIo((uint32_t)(port - base), 0, false);
    }

    if (model == 1)
    {
        return RtlRead((uint32_t)(port - base), bytes);
    }

    int reg = port - base;

    if (reg == 0x10)
    {
        uint32_t v = RemoteRead();

        if (bytes >= 2)
        {
            v |= (uint32_t)RemoteRead() << 8;
        }

        if (bytes == 4)
        {
            v |= (uint32_t)RemoteRead() << 16;
            v |= (uint32_t)RemoteRead() << 24;
        }

        return v;
    }

    if (reg == 0x1F)
    {
        Reset();        // чтение порта сброса
        return 0;
    }

    uint32_t v = 0;

    for (int i = 0; i < bytes; i++)
    {
        v |= (uint32_t)ReadReg((reg + i) & 0x0F) << (8 * i);
    }

    return v;
}


void PcNe2000::Write(uint16_t port, uint32_t value, int bytes)
{
    if (model == 2)
    {
        E1kIo((uint32_t)(port - base), value, true);
        return;
    }

    if (model == 1)
    {
        RtlWrite((uint32_t)(port - base), value, bytes);
        return;
    }

    int reg = port - base;

    if (reg == 0x10)
    {
        for (int i = 0; i < bytes; i++)
        {
            RemoteWrite((uint8_t)(value >> (8 * i)));
        }

        return;
    }

    if (reg == 0x1F)
    {
        return;
    }

    for (int i = 0; i < bytes; i++)
    {
        WriteReg((reg + i) & 0x0F, (uint8_t)(value >> (8 * i)));
    }
}


// отладка (headless): кадры сети — кратко, первые 3000
static void NetTrace(const char* dir, const uint8_t* f, size_t n)
{
    static int traced = 0;

    if (!pcTrace || traced >= 3000 || n < 14)
    {
        return;
    }

    traced++;

    uint16_t type = (uint16_t)((f[12] << 8) | f[13]);

    std::fprintf(pcTrace, "net %s len=%zu type=%04X", dir, n, type);

    if (type == 0x0800 && n >= 34)
    {
        const uint8_t* ip = f + 14;
        int ihl = (ip[0] & 15) * 4;

        std::fprintf(pcTrace, " %u.%u.%u.%u->%u.%u.%u.%u proto=%u", ip[12], ip[13], ip[14], ip[15], ip[16], ip[17], ip[18], ip[19], ip[9]);

        if ((ip[9] == 6 || ip[9] == 17) && n >= (size_t)(14 + ihl + 4))
        {
            const uint8_t* t = ip + ihl;

            std::fprintf(pcTrace, " %u->%u", (t[0] << 8) | t[1], (t[2] << 8) | t[3]);

            if (ip[9] == 6 && n >= (size_t)(14 + ihl + 14))
            {
                std::fprintf(pcTrace, " flags=%02X", t[13]);
            }

            // DHCP: тип сообщения (опция 53)
            if (ip[9] == 17 && n >= (size_t)(14 + ihl + 8 + 240))
            {
                const uint8_t* d = t + 8;
                size_t dl = n - (14 + ihl + 8);

                for (size_t i = 240; i + 2 < dl && d[i] != 255;)
                {
                    if (d[i] == 0)
                    {
                        i++;
                        continue;
                    }

                    if (d[i] == 53)
                    {
                        std::fprintf(pcTrace, " dhcp=%u chaddr=%02X:%02X:%02X:%02X:%02X:%02X dst=%02X:%02X:%02X:%02X:%02X:%02X flags=%02X%02X",
                            d[i + 2], d[28], d[29], d[30], d[31], d[32], d[33], f[0], f[1], f[2], f[3], f[4], f[5], d[10], d[11]);
                    }

                    i += 2 + d[i + 1];
                }
            }
        }
    }
    else if (type == 0x0806 && n >= 42)
    {
        std::fprintf(pcTrace, " arp op=%u %u.%u.%u.%u->%u.%u.%u.%u", f[21], f[28], f[29], f[30], f[31], f[38], f[39], f[40], f[41]);
    }

    std::fprintf(pcTrace, "\n");

}


void PcNe2000::Transmit()
{
    uint32_t start = (uint32_t)tpsr << 8;
    uint32_t length = std::min<uint32_t>(tbcr, sizeof(memory) - start);

    if (cable && start >= 0x4000 && length >= 14)
    {
        NetTrace("tx", memory + start, length);
        nat.Send(memory + start, length);
    }

    tsr = 0x01;
    isr |= 0x02;        // PTX
    cr &= ~0x04;

    UpdateIrq();
}


bool PcNe2000::Receive(const std::vector<uint8_t>& frame)
{
    if (model == 2)
    {
        return E1kReceive(frame);
    }

    if (model == 1)
    {
        return RtlReceive(frame);
    }

    if ((cr & 0x01) || frame.size() < 6)
    {
        return false;
    }

    // фильтр: свой адрес, широковещательные (если разрешены) или всё (promiscuous)
    bool broadcast = frame[0] == 0xFF && frame[1] == 0xFF && frame[2] == 0xFF;
    bool mine = std::memcmp(frame.data(), nat.guestMac, 6) == 0;

    if (!mine && !(broadcast && (rcr & 0x04)) && !(rcr & 0x10) && !((frame[0] & 1) && (rcr & 0x08)))
    {
        return true;
    }

    NetTrace(mine || broadcast ? "rx" : "rx(filtered?)", frame.data(), frame.size());

    uint32_t total = (uint32_t)std::max<size_t>(frame.size(), 60) + 4;
    uint32_t pages = (total + 255) / 256;

    uint32_t ring = (uint32_t)(pstop - pstart);
    uint32_t free = (bnry > curr) ? (uint32_t)(bnry - curr) : ring - (uint32_t)(curr - bnry);

    if (pages >= free)
    {
        isr |= 0x10;        // переполнение
        UpdateIrq();
        return false;
    }

    uint8_t next = (uint8_t)(curr + pages);

    if (next >= pstop)
    {
        next = (uint8_t)(next - ring);
    }

    uint32_t at = (uint32_t)curr << 8;

    auto put = [&](uint8_t v)
    {
        if (at >= (uint32_t)pstop << 8)
        {
            at = (uint32_t)pstart << 8;
        }

        if (at < sizeof(memory))
        {
            memory[at] = v;
        }

        at++;
    };

    put(0x01);
    put(next);
    put((uint8_t)(total & 0xFF));
    put((uint8_t)(total >> 8));

    for (size_t i = 0; i < total - 4; i++)
    {
        put(i < frame.size() ? frame[i] : 0);
    }

    curr = next;
    rsr = 0x01;
    isr |= 0x01;        // PRX

    UpdateIrq();
    return true;
}


void PcNe2000::Update()
{
    if (!cable)
    {
        return;
    }

    double now = NowMs();

    if (now - lastPoll < 1.0)
    {
        return;
    }

    lastPoll = now;

    if (model == 1)
    {
        RtlIrq();
    }
    else if (model == 2)
    {
        E1kIrq();
    }

    nat.Poll();

    while (!nat.incoming.empty())
    {
        // RTL8139: кадр — только когда прерывание приёма разрешено и прошлое уже обработано. NAT отвечает
        // мгновенно, ещё в обработке передачи (IMR = 0): драйвер Realtek тогда сбрасывает ROK, не читая кольцо
        if (model == 1 && (rtlCr & 0x08) && (!(rtlImr & 0x0001) || (rtlIsr & 0x0001)))
        {
            break;
        }

        if (!Receive(nat.incoming.front()))
        {
            break;      // буфер полон: подождём, пока драйвер заберёт кадры
        }

        nat.incoming.pop_front();
    }
}


// ============================================================
// Самопроверка NAT: TCP-соединение гостя с сервером на этом компьютере
// ============================================================

bool PcNatSelfTest()
{
    PcNat nat;

    SOCKET server = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);

    sockaddr_in a{};

    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    socklen_t length = sizeof(a);

    if (server == INVALID_SOCKET || bind(server, (sockaddr*)&a, sizeof(a)) != 0 || listen(server, 1) != 0 ||
        getsockname(server, (sockaddr*)&a, &length) != 0)
    {
        return false;
    }

    uint16_t port = ntohs(a.sin_port);

    // кадр гостя: IP 10.0.2.15:40000 -> 10.0.2.2:port
    auto frame = [&](uint8_t flags, uint32_t seq, uint32_t ack, const char* data)
    {
        size_t n = data ? std::strlen(data) : 0;
        std::vector<uint8_t> f(14 + 20 + 20 + n, 0);

        f[12] = 0x08;
        uint8_t* ip = f.data() + 14;

        ip[0] = 0x45;
        Put16(ip + 2, (uint16_t)(40 + n));
        ip[8] = 64;
        ip[9] = 6;
        Put32(ip + 12, NetGuest);
        Put32(ip + 16, NetGateway);

        uint8_t* t = ip + 20;

        Put16(t, 40000);
        Put16(t + 2, port);
        Put32(t + 4, seq);
        Put32(t + 8, ack);
        t[12] = 5 << 4;
        t[13] = flags;
        Put16(t + 14, 65535);

        if (n)
        {
            std::memcpy(t + 20, data, n);
        }

        nat.Send(f.data(), f.size());
    };

    auto waitFrame = [&](uint8_t flags, std::string* payload) -> uint32_t
    {
        for (int i = 0; i < 200; i++)
        {
            nat.Poll();

            while (!nat.incoming.empty())
            {
                std::vector<uint8_t> f = nat.incoming.front();

                nat.incoming.pop_front();

                if (f.size() >= 54 && f[23] == 6 && (f[47] & flags) == flags)
                {
                    if (payload)
                    {
                        *payload = std::string((const char*)f.data() + 54, f.size() - 54);
                    }

                    return Be32(f.data() + 38);
                }
            }

            Sleep(5);
        }

        return 0;
    };

    frame(0x02, 1000, 0, nullptr);                  // SYN

    SOCKET peer = INVALID_SOCKET;

    for (int i = 0; i < 100 && peer == INVALID_SOCKET; i++)
    {
        nat.Poll();

        fd_set r;

        FD_ZERO(&r);
        FD_SET(server, &r);

        timeval tv{ 0, 10000 };

        if (select((int)server + 1, &r, nullptr, nullptr, &tv) > 0)
        {
            peer = accept(server, nullptr, nullptr);
        }
    }

    uint32_t isn = waitFrame(0x12, nullptr);         // SYN-ACK

    bool ok = peer != INVALID_SOCKET && isn != 0;

    if (ok)
    {
        frame(0x18, 1001, isn + 1, "hello");

        char buffer[16] = {};

        int got = recv(peer, buffer, 5, 0);

        ok = got == 5 && std::memcmp(buffer, "hello", 5) == 0;

        send(peer, "world", 5, 0);

        std::string reply;

        ok = ok && waitFrame(0x18, &reply) && reply == "world";
    }

    if (peer != INVALID_SOCKET)
    {
        closesocket(peer);
    }

    closesocket(server);

    return ok;
}


// ============================================================
// Проверка интернета через NAT «как гость»: DHCP, DNS через 10.0.2.3, HTTP-запрос к найденному адресу.
// Печатает каждый шаг (dimocli --test-inet на телефоне, DimoboxCore.exe --test-inet на ПК)
// ============================================================

bool PcNatInternetTest(const char* host)
{
    PcNat nat;
#ifdef __ANDROID__
    if (const char* dns = std::getenv("DIMOBOX_DNS"))
        nat.Configure("user", dns, "", "127.0.0.1", "");
    if (!nat.Error().empty()) return false;
#endif

    // кадр гостя: IPv4 10.0.2.15 -> dst, протокол proto, данные body
    auto sendIp = [&](uint8_t proto, uint32_t dst, const std::vector<uint8_t>& body)
    {
        std::vector<uint8_t> f(14 + 20 + body.size(), 0);

        std::memcpy(f.data() + 6, nat.guestMac, 6);
        f[12] = 0x08;

        uint8_t* ip = f.data() + 14;

        ip[0] = 0x45;
        Put16(ip + 2, (uint16_t)(20 + body.size()));
        ip[8] = 64;
        ip[9] = proto;
        Put32(ip + 12, NetGuest);
        Put32(ip + 16, dst);
        Put16(ip + 10, Fold(SumWords(ip, 20)));
        std::memcpy(ip + 20, body.data(), body.size());

        nat.Send(f.data(), f.size());
    };

    // ответ NAT нужного протокола (17 — UDP, 6 — TCP); ждём до ms миллисекунд
    auto waitIp = [&](uint8_t proto, int ms, std::vector<uint8_t>& out) -> bool
    {
        double end = NowMs() + ms;

        while (NowMs() < end)
        {
            nat.Poll();

            while (!nat.incoming.empty())
            {
                std::vector<uint8_t> f = std::move(nat.incoming.front());

                nat.incoming.pop_front();

                if (f.size() >= 34 && Be16(f.data() + 12) == 0x0800 && f[23] == proto)
                {
                    out.assign(f.begin() + 34, f.end());
                    return true;
                }
            }

            Sleep(2);
        }

        return false;
    };

#ifdef __ANDROID__
    if (nat.androidSockets->submit) std::printf("inet: DNS via Android system resolver\n");
    else
#endif
    std::printf("inet: host DNS server used by NAT: %u.%u.%u.%u\n",
        nat.dnsServer >> 24, (nat.dnsServer >> 16) & 255, (nat.dnsServer >> 8) & 255, nat.dnsServer & 255);

    // 0. ping 8.8.8.8 через хост
    {
        std::vector<uint8_t> echo = { 8, 0, 0, 0, 0x12, 0x34, 0, 1, 'd', 'i', 'm', 'o' };

        Put16(echo.data() + 2, Fold(SumWords(echo.data(), echo.size())));

        double start = NowMs();
        std::vector<uint8_t> pong;

        sendIp(1, 0x08080808, echo);

        bool got = waitIp(1, 4000, pong) && pong.size() >= 8 && pong[0] == 0 && Be16(pong.data() + 4) == 0x1234 &&
            Fold(SumWords(pong.data(), pong.size())) == 0;

        if (got)
        {
            std::printf("inet: ping 8.8.8.8: reply, %.0f ms\n", NowMs() - start);
        }
        else
        {
            std::printf("inet: ping 8.8.8.8: no reply\n");
        }
    }

    // 1. DNS: запрос A-записи к 10.0.2.3
    std::vector<uint8_t> q = { 0x12, 0x34, 0x01, 0x00, 0, 1, 0, 0, 0, 0, 0, 0 };

    for (const char* p = host; *p;)
    {
        const char* dot = std::strchr(p, '.');
        size_t n = dot ? (size_t)(dot - p) : std::strlen(p);

        q.push_back((uint8_t)n);
        q.insert(q.end(), p, p + n);
        p += n + (dot ? 1 : 0);
    }

    q.insert(q.end(), { 0, 0, 1, 0, 1 });

    std::vector<uint8_t> udp(8 + q.size(), 0);

    Put16(udp.data(), 50053);
    Put16(udp.data() + 2, 53);
    Put16(udp.data() + 4, (uint16_t)udp.size());
    std::memcpy(udp.data() + 8, q.data(), q.size());

    uint32_t address = 0;
    std::vector<uint8_t> reply;

    for (int attempt = 0; attempt < 3 && !address; attempt++)
    {
        sendIp(17, NetDns, udp);

        if (!waitIp(17, 2000, reply) || reply.size() < 8 + 12)
        {
            std::printf("inet: DNS attempt %d: no reply\n", attempt + 1);
            continue;
        }

        const uint8_t* d = reply.data() + 8;
        size_t n = reply.size() - 8;
        size_t at = 12;

        // пропустить вопрос
        while (at < n && d[at])
        {
            at += d[at] + 1;
        }

        at += 5;

        for (int i = 0; i < Be16(d + 6) && at + 12 <= n; i++)
        {
            // имя: метки до нуля или ссылка (2 байта)
            while (at < n && d[at] && !(d[at] & 0xC0))
            {
                at += d[at] + 1;
            }

            at += (at < n && (d[at] & 0xC0)) ? 2 : 1;

            if (at + 10 > n)
            {
                break;
            }

            uint16_t type = Be16(d + at), len = Be16(d + at + 8);

            if (type == 1 && len == 4 && at + 14 <= n)
            {
                address = Be32(d + at + 10);
                break;
            }

            at += 10 + len;
        }

        std::printf("inet: DNS attempt %d: reply %zu bytes, rcode %u, answers %u\n", attempt + 1, n, d[3] & 15, Be16(d + 6));
    }

    if (!address)
    {
        std::printf("inet: FAIL - DNS\n");
        return false;
    }

    std::printf("inet: %s = %u.%u.%u.%u\n", host, address >> 24, (address >> 16) & 255, (address >> 8) & 255, address & 255);

    // 2. TCP на порт 80
    auto tcp = [&](uint8_t flags, uint32_t seq, uint32_t ack, const std::string& data)
    {
        std::vector<uint8_t> t(20 + data.size(), 0);

        Put16(t.data(), 50080);
        Put16(t.data() + 2, 80);
        Put32(t.data() + 4, seq);
        Put32(t.data() + 8, ack);
        t[12] = 5 << 4;
        t[13] = flags;
        Put16(t.data() + 14, 65535);
        std::memcpy(t.data() + 20, data.data(), data.size());
        Put16(t.data() + 16, L4Checksum(NetGuest, address, 6, t.data(), t.size()));

        sendIp(6, address, t);
    };

    tcp(0x02, 5000, 0, "");

    std::vector<uint8_t> seg;

    if (!waitIp(6, 5000, seg) || seg.size() < 20 || (seg[13] & 0x12) != 0x12)
    {
        std::printf("inet: FAIL - TCP connect (%s)\n", seg.size() >= 20 ? "RST" : "no answer");
        return false;
    }

    uint32_t server = Be32(seg.data() + 4) + 1;

    std::printf("inet: TCP connected\n");

    std::string get = std::string("GET / HTTP/1.0\r\nHost: ") + host + "\r\n\r\n";

    tcp(0x18, 5001, server, get);

    std::string page;
    double end = NowMs() + 5000;

    while (NowMs() < end && page.size() < 12)
    {
        if (!waitIp(6, 500, seg) || seg.size() < 20)
        {
            continue;
        }

        size_t header = (size_t)(seg[12] >> 4) * 4;

        if (seg.size() > header)
        {
            page.append((const char*)seg.data() + header, seg.size() - header);
            server += (uint32_t)(seg.size() - header);
            tcp(0x10, 5001 + (uint32_t)get.size(), server, "");
        }
    }

    tcp(0x14, 5001 + (uint32_t)get.size(), server, "");
    nat.Poll();

    bool ok = page.compare(0, 5, "HTTP/") == 0;

    std::printf("inet: HTTP reply: %s\n", ok ? page.substr(0, page.find('\r')).c_str() : "none");
    std::printf("inet: %s\n", ok ? "OK" : "FAIL - HTTP");

    return ok;
}



// ============================================================
// Realtek RTL8139 (10EC:8139): кольцо приёма и 4 дескриптора передачи в памяти гостя (bus master)
// ============================================================

template <typename T> static void SetByte(T& value, uint32_t index, uint8_t v)
{
    uint32_t shift = 8 * index;

    value = (T)((value & ~((T)0xFF << shift)) | ((T)v << shift));
}


void PcNe2000::RtlReset()
{
    for (int i = 0; i < 4; i++)
    {
        rtlTsd[i] = 0x2000;     // OWN: дескриптор у драйвера
        rtlTsad[i] = 0;
    }

    rtlRbStart = 0;
    rtlRcr = 0;
    rtlTcr = 0x74000000;
    rtlImr = 0;
    rtlIsr = 0;
    rtlCapr = 0xFFF0;
    rtlCbr = 0;
    rtlCr = 0;
    rtl9346 = 0;
    rtlBmcr = 0x3100;
    rtlErsr = 0;
    std::memset(rtlMar, 0, sizeof(rtlMar));
    std::memset(rtlConfig, 0, sizeof(rtlConfig));
    rtlConfig[1] = 0x00;

    // EEPROM: подпись 8129h, ID PCI, MAC
    std::memset(eeprom, 0, sizeof(eeprom));
    eeprom[0] = 0x8129;
    eeprom[1] = 0x10EC;
    eeprom[2] = 0x8139;
    eeprom[3] = 0x10EC;
    eeprom[4] = 0x8139;
    eeprom[5] = 0x4D10;

    for (int i = 0; i < 3; i++)
    {
        eeprom[7 + i] = (uint16_t)(nat.guestMac[i * 2] | (nat.guestMac[i * 2 + 1] << 8));
    }

    eeBits = 0;
    eeShift = 0;
    eeOut = 0;
    eeDo = false;
    eeSk = false;
    eeCs = false;
}


void PcNe2000::RtlIrq()
{
    if (rtlIsr & rtlImr)
    {
        m.RaiseIrq(Irq);
    }
}


// 93C46: CS, тактовый сигнал SK, вход DI; READ — 1, 10, 6 бит адреса, затем 16 бит данных (старшим вперёд)
void PcNe2000::EepromWrite(uint8_t v)
{
    bool cs = (v & 0x08) != 0;
    bool sk = (v & 0x04) != 0;
    bool di = (v & 0x02) != 0;

    if (!cs)
    {
        eeCs = false;
        eeBits = 0;
        eeShift = 0;
        eeOut = 0;
        eeDo = false;
        eeSk = sk;
        return;
    }

    if (!eeCs)
    {
        eeCs = true;
        eeBits = 0;
        eeShift = 0;
        eeOut = 0;
    }

    if (sk && !eeSk)
    {
        if (eeOut > 0)
        {
            eeDo = (eeData & 0x8000) != 0;
            eeData = (uint16_t)(eeData << 1);
            eeOut--;
        }
        else if (eeBits > 0 || di)
        {
            // нули до стартового бита пропускаются
            eeShift = (eeShift << 1) | (di ? 1u : 0u);
            eeBits++;

            if (eeBits == 9)
            {
                uint32_t op = (eeShift >> 6) & 3;
                uint32_t address = eeShift & 0x3F;

                if (op == 2)
                {
                    eeData = eeprom[address];
                    eeOut = 16;
                    eeDo = false;
                }

                eeBits = 0;
                eeShift = 0;
            }
        }
    }

    eeSk = sk;
}


uint8_t PcNe2000::RtlReadByte(uint32_t offset)
{
    uint32_t ring = 8192u << ((rtlRcr >> 11) & 3);

    auto byteOf = [&](uint32_t value, uint32_t base) { return (uint8_t)(value >> (8 * (offset - base))); };

    if (offset < 6)
    {
        return nat.guestMac[offset];
    }

    if (offset >= 0x08 && offset < 0x10)
    {
        return rtlMar[offset - 0x08];
    }

    if (offset >= 0x10 && offset < 0x20)
    {
        return byteOf(rtlTsd[(offset - 0x10) / 4], offset & ~3u);
    }

    if (offset >= 0x20 && offset < 0x30)
    {
        return byteOf(rtlTsad[(offset - 0x20) / 4], offset & ~3u);
    }

    switch (offset)
    {
    case 0x30: case 0x31: case 0x32: case 0x33:
        return byteOf(rtlRbStart, 0x30);

    case 0x34: case 0x35:
        return (uint8_t)(rtlErbcr >> (8 * (offset - 0x34)));

    case 0x36:
        return rtlErsr;

    case 0x37:
    {
        // BUFE: прочитано всё, что принято
        uint32_t read = ((uint32_t)rtlCapr + 16) % ring;

        return (uint8_t)((rtlCr & 0x0C) | (read == rtlCbr ? 0x01 : 0x00));
    }

    case 0x38: case 0x39:
        return byteOf(rtlCapr, 0x38);

    case 0x3A: case 0x3B:
        return byteOf(rtlCbr, 0x3A);

    case 0x3C: case 0x3D:
        return byteOf(rtlImr, 0x3C);

    case 0x3E: case 0x3F:
        return byteOf(rtlIsr, 0x3E);

    case 0x40: case 0x41: case 0x42: case 0x43:
        return byteOf(rtlTcr, 0x40);

    case 0x44: case 0x45: case 0x46: case 0x47:
        return byteOf(rtlRcr, 0x44);

    case 0x48: case 0x49: case 0x4A: case 0x4B:
        return byteOf((uint32_t)(NowMs() * 33000.0), 0x48);     // таймер ~33 МГц

    case 0x50:
        return (uint8_t)((rtl9346 & 0xFE) | (eeDo ? 0x01 : 0x00));

    case 0x51: return rtlConfig[0];
    case 0x52: return rtlConfig[1];
    case 0x58: return 0x00;                     // MSR: связь есть, 100 Мбит/с
    case 0x59: return rtlConfig[3];
    case 0x5A: return rtlConfig[4];

    case 0x60: case 0x61:
    {
        // TSAD: OWN 0-3, TABT 4-7, TUN 8-11, TOK 12-15
        uint16_t v = 0;

        for (int i = 0; i < 4; i++)
        {
            v |= (rtlTsd[i] & 0x2000) ? (uint16_t)(1u << i) : 0;
            v |= (rtlTsd[i] & 0x8000) ? (uint16_t)(1u << (12 + i)) : 0;
        }

        return byteOf(v, 0x60);
    }

    case 0x62: case 0x63: return byteOf(rtlBmcr, 0x62);
    case 0x64: case 0x65: return byteOf(0x782D, 0x64);          // BMSR: связь, автосогласование готово
    case 0x66: case 0x67: return byteOf(0x05E1, 0x66);          // ANAR
    case 0x68: case 0x69: return byteOf(0x45E1, 0x68);          // ANLPAR
    case 0x6A: case 0x6B: return byteOf(0x0001, 0x6A);          // ANER

    default:
        return 0;
    }
}


void PcNe2000::RtlWriteByte(uint32_t offset, uint8_t v)
{

    // MAC меняется только в режиме записи конфигурации (9346CR = C0h)
    if (offset < 6)
    {
        if ((rtl9346 & 0xC0) == 0xC0)
        {
            nat.guestMac[offset] = v;
        }
        return;
    }

    if (offset >= 0x08 && offset < 0x10)
    {
        rtlMar[offset - 0x08] = v;
        return;
    }

    if (offset >= 0x20 && offset < 0x30)
    {
        SetByte(rtlTsad[(offset - 0x20) / 4], offset - (offset & ~3u), v);
        return;
    }

    switch (offset)
    {
    case 0x30: case 0x31: case 0x32: case 0x33:
        SetByte(rtlRbStart, offset - (0x30), v);
        return;

    case 0x37:
        if (v & 0x10)
        {
            // программный сброс: регистры приёма и передачи, MAC остаётся
            uint8_t mac[6];

            std::memcpy(mac, nat.guestMac, 6);
            RtlReset();
            std::memcpy(nat.guestMac, mac, 6);
            return;
        }

        if ((v & 0x08) && !(rtlCr & 0x08))
        {
            rtlCbr = 0;
        }

        rtlCr = (uint8_t)(v & 0x0C);
        return;

    case 0x36:
        rtlErsr &= (uint8_t)~v;
        return;

    case 0x38: case 0x39:
        SetByte(rtlCapr, offset - (0x38), v);
        return;

    case 0x3C: case 0x3D:
        SetByte(rtlImr, offset - (0x3C), v);
        RtlIrq();
        return;

    case 0x3E: case 0x3F:
        rtlIsr &= (uint16_t)~((uint16_t)v << (8 * (offset - 0x3E)));
        RtlIrq();
        return;

    case 0x40: case 0x41: case 0x42:
        SetByte(rtlTcr, offset - (0x40), v);
        return;

    case 0x44: case 0x45: case 0x46: case 0x47:
        SetByte(rtlRcr, offset - (0x44), v);
        return;

    case 0x4C: case 0x4D: case 0x4E: case 0x4F:
        return;     // MPC: запись обнуляет счётчик пропущенных

    case 0x50:
        // EEM = 01: автозагрузка настроек из EEPROM. Настоящий чип заканчивает её за ~2 мс и сам сбрасывает EEM в 00;
        // драйвер XP (rtl8139.sys) ждёт этого в цикле, иначе «Запуск устройства невозможен (код 10)»
        if ((v & 0xC0) == 0x40)
        {
            rtl9346 = (uint8_t)(v & 0x3F);

            for (int i = 0; i < 6; i++)
            {
                nat.guestMac[i] = (uint8_t)(eeprom[7 + i / 2] >> (8 * (i & 1)));
            }
            return;
        }

        rtl9346 = v;

        if ((v & 0xC0) == 0x80)
        {
            EepromWrite(v);
        }
        return;

    case 0x51: rtlConfig[0] = v; return;
    case 0x52: rtlConfig[1] = v; return;
    case 0x59: rtlConfig[3] = v; return;
    case 0x5A: rtlConfig[4] = v; return;

    case 0x62: case 0x63:
        SetByte(rtlBmcr, offset - (0x62), v);
        rtlBmcr &= 0x7FFF;      // сброс PHY сразу закончен
        return;

    default:
        return;
    }
}


uint32_t PcNe2000::RtlRead(uint32_t offset, int bytes)
{
    uint32_t v = 0;

    for (int i = 0; i < bytes; i++)
    {
        v |= (uint32_t)RtlReadByte(offset + (uint32_t)i) << (8 * i);
    }

    return v;
}


void PcNe2000::RtlWrite(uint32_t offset, uint32_t value, int bytes)
{
    // дескриптор передачи: запись с OWN = 0 запускает отправку
    if (offset >= 0x10 && offset < 0x20)
    {
        int index = (int)((offset - 0x10) / 4);
        uint32_t shift = 8 * (offset & 3);
        uint32_t mask = (bytes == 4 ? 0xFFFFFFFFu : ((1u << (8 * bytes)) - 1)) << shift;

        rtlTsd[index] = (rtlTsd[index] & ~mask) | ((value << shift) & mask);

        if ((mask & 0x2000) && !(rtlTsd[index] & 0x2000))
        {
            RtlTransmit(index);
        }
        return;
    }

    // IMR и ISR одним словом: сначала подтверждение, потом маска (иначе лишнее прерывание)
    if (offset == 0x3C && bytes == 4)
    {
        rtlIsr &= (uint16_t)~(value >> 16);
        rtlImr = (uint16_t)value;
        RtlIrq();
        return;
    }

    for (int i = 0; i < bytes; i++)
    {
        RtlWriteByte(offset + (uint32_t)i, (uint8_t)(value >> (8 * i)));
    }
}


void PcNe2000::RtlTransmit(int index)
{
    uint32_t size = rtlTsd[index] & 0x1FFF;
    uint32_t address = rtlTsad[index];

    if (size >= 14 && size <= 1792 && (uint64_t)address + size <= m.ramSize && (rtlCr & 0x04))
    {
        std::vector<uint8_t> frame(m.ram + address, m.ram + address + size);

        if (cable)
        {
            NetTrace("tx", frame.data(), frame.size());
            nat.Send(frame.data(), frame.size());
        }
    }

    rtlTsd[index] |= 0x2000 | 0x8000;     // OWN, TOK
    rtlIsr |= 0x0004;                      // TOK

    RtlIrq();
}


bool PcNe2000::RtlReceive(const std::vector<uint8_t>& frame)
{
    if (!(rtlCr & 0x08) || frame.size() < 14)
    {
        return true;        // приём выключен: кадр пропадает
    }

    bool broadcast = frame[0] == 0xFF && frame[1] == 0xFF && frame[2] == 0xFF && frame[3] == 0xFF && frame[4] == 0xFF &&
        frame[5] == 0xFF;
    bool multicast = !broadcast && (frame[0] & 1);
    bool mine = std::memcmp(frame.data(), nat.guestMac, 6) == 0;

    bool accept = (rtlRcr & 0x01) || (mine && (rtlRcr & 0x02)) || (multicast && (rtlRcr & 0x04)) ||
        (broadcast && (rtlRcr & 0x08));

    if (!accept)
    {
        return true;
    }

    NetTrace("rx", frame.data(), frame.size());

    uint32_t ring = 8192u << ((rtlRcr >> 11) & 3);
    uint32_t length = (uint32_t)std::max<size_t>(frame.size(), 60) + 4;     // с CRC
    uint32_t need = (4 + length + 3) & ~3u;

    uint32_t read = ((uint32_t)rtlCapr + 16) % ring;
    uint32_t write = rtlCbr % ring;
    uint32_t free = read > write ? read - write : ring - (write - read);

    if (need + 16 >= free)
    {
        rtlIsr |= 0x0010;       // RXOVW
        RtlIrq();
        return false;           // подождём, пока драйвер освободит кольцо
    }

    uint16_t status = (uint16_t)(0x0001 | (broadcast ? 0x2000 : 0) | (mine ? 0x4000 : 0) | (multicast ? 0x8000 : 0));

    std::vector<uint8_t> packet(4 + length, 0);

    packet[0] = (uint8_t)status;
    packet[1] = (uint8_t)(status >> 8);
    packet[2] = (uint8_t)length;
    packet[3] = (uint8_t)(length >> 8);
    std::memcpy(packet.data() + 4, frame.data(), frame.size());

    // CRC32 кадра (как у настоящей карты и QEMU)
    {
        uint32_t crc = 0xFFFFFFFF;
        size_t frameBytes = length - 4;

        for (size_t i = 0; i < frameBytes; i++)
        {
            crc ^= packet[4 + i];

            for (int k = 0; k < 8; k++)
            {
                crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1)));
            }
        }

        crc = ~crc;

        for (int k = 0; k < 4; k++)
        {
            packet[4 + frameBytes + k] = (uint8_t)(crc >> (8 * k));
        }
    }

    // WRAP = 1: пишем за конец кольца (драйвер выделил запас), иначе — с начала кольца
    bool wrap = (rtlRcr & 0x80) != 0;

    for (size_t i = 0; i < packet.size(); i++)
    {
        uint32_t offset = wrap ? write + (uint32_t)i : (write + (uint32_t)i) % ring;
        uint32_t address = rtlRbStart + offset;

        if (address < m.ramSize)
        {
            m.ram[address] = packet[i];
        }
    }

    m.CodeWritten(rtlRbStart + write, (uint32_t)packet.size());

    rtlCbr = (uint16_t)((write + need) % ring);
    rtlIsr |= 0x0001;       // ROK
    rtlErsr = 0x09;         // EROK, ERGood: пакет принят целиком
    rtlErbcr = (uint16_t)length;

    RtlIrq();
    return true;
}


// Проверка реальных локальных сокетов с имитацией ответов гостевой сетевой карты.
bool PcNetworkSettingsTest()
{
    int failed=0;
    auto check=[&](bool ok,const char* label) {std::printf("%s %s\n",ok?"PASS":"FAIL",label);if(!ok)failed++;};
    uint32_t ip=0; std::string error; std::vector<PcPortForward> rules;
    check(PcParseIpv4("8.8.8.8",ip)&&ip==0x08080808,"DNS IPv4 parser");
    check(!PcParseIpv4("1.2.3.999",ip)&&!PcParseIpv4("1.2.3.4junk",ip),"reject invalid DNS");
    check(PcParsePortForwards("tcp:8080:80;udp:5353:53",rules,error)&&rules.size()==2,"parse TCP and UDP rules");
    check(!PcParsePortForwards("tcp:8080:80;tcp:8080:81",rules,error)&&!PcParsePortForwards("udp:0:53",rules,error),"reject duplicate or zero ports");
    PcNat nat;
    nat.Configure("user","1.1.1.1","","127.0.0.1","");
    check(nat.Error().empty()&&nat.dnsServer==0x01010101,"configured DNS reaches NAT");
    check(HostAddress(NetDns,53,nat.dnsServer)==0x01010101 &&
        HostAddress(0xC0000201,53,nat.dnsServer)==0xC0000201 &&
        HostAddress(NetGateway,80,nat.dnsServer)==0x7F000001,"TCP and UDP virtual DNS, explicit destination and gateway");
#ifdef __ANDROID__
    check(!nat.androidSockets->submit,"explicit DNS bypasses automatic system lookup");
    // Контролируемый ответ без внешней сети. Проверяем обработку ID, порта,
    // отмену запроса при смене режима и закрытие обоих дескрипторов.
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_DGRAM, 0, pair) == 0)
    {
        auto& resolver = *nat.androidSockets;
        resolver.result = [](int fd, int*, uint8_t* dst, size_t n) -> int
        {
            int got = (int)recv(fd, dst, n, MSG_DONTWAIT);
            close(fd);
            return got;
        };
        resolver.cancel = [](int fd) { close(fd); };
        std::vector<uint8_t> query = {0xAB,0xCD,1,0,0,1,0,0,0,0,0,0,0,0,1,0,1};
        resolver.queries.push_back({pair[0],NetGuest,51423,NowMs(),query});
        resolver.queries.push_back({pair[1],NetGuest,51424,NowMs(),query});
        query[0]=0; query[1]=1; query[2]=0x81; query[3]=0x83;
        send(pair[1],query.data(),query.size(),MSG_NOSIGNAL);
        nat.Poll();
        const auto& frames=nat.incoming;
        check(frames.size()==1 && frames[0].size()==42+query.size() && Be32(frames[0].data()+26)==NetDns &&
            Be16(frames[0].data()+36)==51423 && Be16(frames[0].data()+42)==0xABCD &&
            frames[0][45]==0x83 && resolver.queries.size()==1,"Android DNS reply keeps guest ID, source, port and NXDOMAIN");
        nat.Configure("none","","","127.0.0.1","");
        check(nat.incoming.empty() && !nat.androidSockets &&
            fcntl(pair[0],F_GETFD)==-1 && fcntl(pair[1],F_GETFD)==-1,"Android DNS closes completed and cancelled requests");
    }
    else check(false,"Android DNS local test sockets");
#endif
    nat.Configure("user","not-an-ip","","127.0.0.1","");
    check(!nat.Error().empty()&&!nat.enabled,"invalid settings disable backend with error");
    nat.Configure("tap","","","127.0.0.1","bad-id");
    check(!nat.Error().empty()&&!nat.enabled,"invalid TAP rejected without fallback to NAT");
    auto socketFor=[](bool udp,uint16_t& port)
    {
        SOCKET sock=socket(AF_INET,udp?SOCK_DGRAM:SOCK_STREAM,udp?IPPROTO_UDP:IPPROTO_TCP);
        sockaddr_in address{};address.sin_family=AF_INET;address.sin_addr.s_addr=htonl(0x7F000001);
        if(sock==INVALID_SOCKET||bind(sock,(sockaddr*)&address,sizeof(address))!=0)return INVALID_SOCKET;
        socklen_t length=sizeof(address);getsockname(sock,(sockaddr*)&address,&length);port=ntohs(address.sin_port);return sock;
    };
    auto frame=[&](bool tcp,uint16_t source,uint16_t target,uint32_t seq,uint32_t ack,uint8_t flags,const std::string& text)
    {
        size_t header=tcp?20:8;
        std::vector<uint8_t> result(14+20+header+text.size(),0);
        std::memcpy(result.data(),GatewayMac,6);std::memcpy(result.data()+6,nat.guestMac,6);Put16(result.data()+12,0x0800);
        auto p=result.data()+14;p[0]=0x45;p[8]=64;p[9]=tcp?6:17;Put16(p+2,(uint16_t)(20+header+text.size()));Put32(p+12,NetGuest);Put32(p+16,NetGateway);Put16(p+10,Fold(SumWords(p,20)));
        auto t=p+20;Put16(t,source);Put16(t+2,target);
        if(tcp) {Put32(t+4,seq);Put32(t+8,ack);t[12]=0x50;t[13]=flags;Put16(t+14,32768);}
        else Put16(t+4,(uint16_t)(8+text.size()));
        std::memcpy(t+header,text.data(),text.size());Put16(t+(tcp?16:6),L4Checksum(NetGuest,NetGateway,tcp?6:17,t,header+text.size()));return result;
    };
    auto pump=[&]() {for(int i=0;i<5;i++){nat.Poll();Sleep(2);}};
    uint16_t udpPort=0;SOCKET client=socketFor(true,udpPort);
    uint16_t listenPort=0;SOCKET reserve=socketFor(true,listenPort);closesocket(reserve);
    nat.Configure("user","","udp:"+std::to_string(listenPort)+":7000","127.0.0.1","");
    check(nat.Error().empty(),"bind UDP forwarding port");
    sockaddr_in server{};server.sin_family=AF_INET;server.sin_addr.s_addr=htonl(0x7F000001);server.sin_port=htons(listenPort);
    sendto(client,"hello",5,0,(sockaddr*)&server,sizeof(server));pump();
    bool udpArrived=!nat.incoming.empty()&&nat.incoming.front().size()>=47&&Be16(nat.incoming.front().data()+36)==7000;
    check(udpArrived,"UDP forwarded into guest");
    if(udpArrived)
    {
        auto packet=std::move(nat.incoming.front());nat.incoming.clear();
        auto response=frame(false,7000,Be16(packet.data()+34),0,0,0,"world");nat.Send(response.data(),response.size());
        u_long nb=1;ioctlsocket(client,FIONBIO,&nb);char bytes[32];int count=-1;
        for(int i=0;i<30&&count<0;i++){count=recv(client,bytes,sizeof(bytes),0);Sleep(2);}
        check(count==5&&std::string(bytes,bytes+5)=="world","UDP reply reaches original host client");
    }
    closesocket(client);nat.incoming.clear();
    reserve=socketFor(false,listenPort);closesocket(reserve);
    nat.Configure("user","","tcp:"+std::to_string(listenPort)+":8000","127.0.0.1","");
    check(nat.Error().empty(),"bind TCP forwarding port");
    client=socket(AF_INET,SOCK_STREAM,IPPROTO_TCP);server.sin_port=htons(listenPort);
    connect(client,(sockaddr*)&server,sizeof(server));pump();
    bool syn=!nat.incoming.empty()&&nat.incoming.front().size()>=54&&(nat.incoming.front()[47]&2);
    check(syn,"incoming TCP produces SYN to guest");
    if(syn)
    {
        auto packet=std::move(nat.incoming.front());nat.incoming.clear();
        uint16_t proxy=Be16(packet.data()+34);uint32_t sequence=Be32(packet.data()+38);
        auto reply=frame(true,8000,proxy,1000,sequence+1,0x12,"");nat.Send(reply.data(),reply.size());nat.incoming.clear();
        send(client,"request",7,0);pump();
        check(!nat.incoming.empty()&&nat.incoming.front().size()>=61,"TCP data delivered to guest after SYN-ACK");
        reply=frame(true,8000,proxy,1001,sequence+8,0x18,"answer");nat.Send(reply.data(),reply.size());
        u_long nb=1;ioctlsocket(client,FIONBIO,&nb);char bytes[32];int count=-1;
        for(int i=0;i<30&&count<0;i++){count=recv(client,bytes,sizeof(bytes),0);Sleep(2);}
        check(count==6&&std::string(bytes,bytes+6)=="answer","TCP guest reply reaches host client");
    }
    closesocket(client);
    nat.Configure("none","","","127.0.0.1","");auto ignored=frame(false,1,2,0,0,0,"x");nat.Send(ignored.data(),ignored.size());
    check(nat.incoming.empty()&&!nat.enabled&&nat.listeners.empty()&&nat.tcp.empty()&&nat.udp.empty(),
        "None closes forwarding and active connections and drops frames");
    std::printf("Network settings tests: %d failed\n",failed);
    return failed==0;
}
