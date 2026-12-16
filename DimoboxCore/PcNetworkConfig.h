#pragma once
#include <cstdint>
#include <string>
#include <vector>

struct PcPortForward
{
    bool udp = false;
    uint16_t hostPort = 0, guestPort = 0;
};
bool PcParseIpv4(const std::string& text, uint32_t& address);
bool PcParsePortForwards(const std::string& text, std::vector<PcPortForward>& rules, std::string& error);
bool PcValidateNetwork(const std::string& mode, const std::string& dns, const std::string& bind,
    const std::string& forwards, const std::string& tap, std::string& error);
