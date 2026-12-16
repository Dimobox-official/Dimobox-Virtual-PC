#pragma once
#include <memory>
#include <cstdint>
#include <string>
#include <vector>
#include <deque>
struct PcTapAdapter { std::string id, name; };
std::vector<PcTapAdapter> PcTapAdapters();
class PcTap
{
public:
    PcTap();
    ~PcTap();
    bool Open(const std::string& id, std::string& error);
    void Send(const uint8_t* bytes, size_t size);
    void Poll(std::deque<std::vector<uint8_t>>& incoming);
private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};
