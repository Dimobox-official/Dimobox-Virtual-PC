#pragma once
#include <cstdint>
#include <string>
#include <vector>

struct PcAppFile
{
    std::string name, url, sha256;
    uint64_t size = 0;
};
struct PcAppEntry
{
    std::string id, title, version, description, license, type, entry;
    std::vector<PcAppFile> files;
    uint64_t Size() const;
};

bool PcAppSafePath(const std::string& path);
bool PcParseAppCatalog(const std::string& text, std::vector<PcAppEntry>& entries, std::string& error);
