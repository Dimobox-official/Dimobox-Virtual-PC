#pragma once
#include <cstdint>
#include <map>
#include <string>
#include <vector>

class PcDesktopApp;
struct M3Environment;
struct M3Runtime;
struct M3Module;

// Отдельный переносимый модуль C/C++: память и файлы ограничены средой приложения.
class PcDesktopWasm
{
public:
    explicit PcDesktopWasm(PcDesktopApp& app);
    ~PcDesktopWasm();
    bool Load(const std::string& name);
    bool Frame(uint32_t milliseconds);
    void Key(uint32_t ascii, uint32_t scan);
    std::string error;
    std::string log;
    std::vector<uint32_t> pixels;
    int width = 320, height = 200;
    uint32_t ticks = 0;

    struct File
    {
        std::string name;
        std::vector<uint8_t> bytes;
        size_t position = 0;
        bool writable = false;
    };
    PcDesktopApp& owner;
    std::map<uint32_t, File> files;
    uint32_t nextFd = 4;
    M3Runtime* runtime = nullptr;

private:
    M3Environment* environment = nullptr;
    M3Module* module = nullptr;
    std::vector<uint8_t> code;
    bool Call(const char* name, const std::vector<uint32_t>& args = {});
};
