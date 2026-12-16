#include "PcNetworkConfig.h"
#include <set>

bool PcParseIpv4(const std::string& text, uint32_t& address)
{
    uint32_t result = 0;
    size_t at = 0;
    for (int part = 0; part < 4; part++)
    {
        unsigned value = 0, digits = 0;
        while (at < text.size() && text[at] >= '0' && text[at] <= '9')
        {
            value = value * 10 + text[at++] - '0';
            if (++digits > 3 || value > 255) return false;
        }
        if (!digits) return false;
        result = (result << 8) | value;
        if (part < 3 && (at == text.size() || text[at++] != '.')) return false;
    }
    if (at != text.size()) return false;
    address = result;
    return true;
}

bool PcParsePortForwards(const std::string& text, std::vector<PcPortForward>& rules, std::string& error)
{
    rules.clear();
    if (text.size() > 2048) { error = "Слишком длинный список портов"; return false; }
    std::vector<PcPortForward> result;
    std::set<unsigned> seen;
    size_t start = 0;
    while (start < text.size())
    {
        size_t end = text.find_first_of(";\r\n", start);
        std::string item = text.substr(start, end == std::string::npos ? end : end - start);
        start = end == std::string::npos ? text.size() : end + 1;
        while (!item.empty() && item.front() == ' ') item.erase(item.begin());
        while (!item.empty() && item.back() == ' ') item.pop_back();
        if (item.empty()) continue;
        size_t colon = item.find(':', 4);
        if ((item.rfind("tcp:", 0) != 0 && item.rfind("udp:", 0) != 0) || colon == std::string::npos)
        { error = "Порты: используйте tcp:8080:80 или udp:5353:53, разделяя правила точкой с запятой"; return false; }
        auto port = [](const std::string& value, uint16_t& out)
        {
            if (value.empty() || value.size() > 5) return false;
            unsigned n = 0;
            for (char c : value) { if (c < '0' || c > '9') return false; n = n * 10 + c - '0'; }
            if (!n || n > 65535) return false;
            out = (uint16_t)n; return true;
        };
        PcPortForward rule;
        rule.udp = item[0] == 'u';
        if (!port(item.substr(4, colon - 4), rule.hostPort) || !port(item.substr(colon + 1), rule.guestPort) ||
            !seen.insert((rule.udp ? 65536u : 0u) + rule.hostPort).second || result.size() >= 32)
        { error = "Порты должны быть 1–65535, не повторяться внутри протокола; максимум 32 правила"; return false; }
        result.push_back(rule);
    }
    rules = std::move(result);
    return true;
}

bool PcValidateNetwork(const std::string& mode, const std::string& dns, const std::string& bind,
    const std::string& forwards, const std::string& tap, std::string& error)
{
    if (mode != "none" && mode != "user" && mode != "tap") { error = "Неизвестный режим сети"; return false; }
    uint32_t ip = 0;
    if (!dns.empty() && (!PcParseIpv4(dns, ip) || !ip || (ip >> 28) >= 14)) { error = "DNS: укажите адрес IPv4 или оставьте поле пустым"; return false; }
    if (!PcParseIpv4(bind, ip) || (ip >> 28) >= 14) { error = "Неверный адрес прослушивания портов"; return false; }
    if (mode == "tap")
    {
        if (tap.size() != 38 || tap.front() != '{' || tap.back() != '}') { error = "TAP: выберите установленный адаптер"; return false; }
        for (size_t n = 1; n < 37; n++)
        {
            char c = tap[n];
            if (n == 9 || n == 14 || n == 19 || n == 24) { if (c != '-') { error = "Неверный GUID TAP"; return false; } }
            else if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) { error = "Неверный GUID TAP"; return false; }
        }
    }
    std::vector<PcPortForward> rules;
    return PcParsePortForwards(forwards, rules, error);
}
