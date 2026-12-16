#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <vector>

// An endpoint address can be reused by several configurations and alternate
// settings. Only the currently selected setting describes the live pipe.
class PcUsbDescriptors
{
public:
    using Pipes = std::map<int, int>;
    using Alternates = std::map<int, Pipes>;
    using Interfaces = std::map<int, Alternates>;
    std::map<int, Interfaces> configurations;

    bool Parse(const std::vector<uint8_t>& raw)
    {
        configurations.clear();
        active = 0;
        settings.clear();
        if (raw.size() < 18 || raw[0] != 18 || raw[1] != 1) return false;
        std::size_t pos = raw[0];
        for (int c = 0; c < raw[17]; ++c)
        {
            if (raw.size() - pos < 9 || raw[pos] < 9 || raw[pos + 1] != 2) return false;
            std::size_t total = raw[pos + 2] | (raw[pos + 3] << 8);
            int value = raw[pos + 5];
            if (!value || total < raw[pos] || total > raw.size() - pos || configurations.count(value))
                return false;
            Interfaces& interfaces = configurations[value];
            Pipes* endpoints = nullptr;
            const std::size_t end = pos + total;
            for (pos += raw[pos]; pos < end; pos += raw[pos])
            {
                if (end - pos < 2 || raw[pos] < 2 || raw[pos] > end - pos) return false;
                if (raw[pos + 1] == 4)
                {
                    if (raw[pos] < 9) return false;
                    endpoints = &interfaces[raw[pos + 2]][raw[pos + 3]];
                }
                else if (raw[pos + 1] == 5)
                {
                    if (!endpoints || raw[pos] < 7) return false;
                    (*endpoints)[raw[pos + 2]] = raw[pos + 3] & 3;
                }
            }
        }
        return !configurations.empty();
    }

    bool Select(int value)
    {
        if (value && !configurations.count(value)) return false;
        active = value;
        settings.clear();
        return true;
    }

    bool Supports(int iface, int alt) const
    {
        auto c = configurations.find(active);
        if (c == configurations.end()) return false;
        auto i = c->second.find(iface);
        return i != c->second.end() && i->second.count(alt);
    }

    int Type(int ep) const
    {
        auto c = configurations.find(active);
        if (c == configurations.end()) return -1;
        for (const auto& iface : c->second)
        {
            auto selected = settings.find(iface.first);
            auto alt = iface.second.find(selected != settings.end() ? selected->second : 0);
            if (alt == iface.second.end()) continue;
            auto endpoint = alt->second.find(ep);
            if (endpoint != alt->second.end()) return endpoint->second;
        }
        return -1;
    }

    int active = 0;
    std::map<int, int> settings;
};
