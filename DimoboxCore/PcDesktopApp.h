#pragma once

#include <cstdint>
#include <functional>
#include <memory>

class PcDesktopWasm;
class PcDesktopGpu;
#include <string>
#include <vector>

struct lua_State;

// Переносимое приложение рабочего стола: Lua без доступа к ОС хоста.
class PcDesktopApp
{
public:
    struct Command
    {
        int kind, x, y, w, h;
        uint32_t color;
        std::string text;
        int x2 = 0, y2 = 0;
    };

    std::function<bool(const std::string&, std::vector<uint8_t>&)> read;
    std::function<bool(const std::string&, const std::vector<uint8_t>&)> write;
    std::vector<Command> commands;
    std::unique_ptr<PcDesktopWasm> wasm;
    std::unique_ptr<PcDesktopGpu> gpu;
    bool wantsText = true;
    std::string title = "Application";
    std::string error;

    PcDesktopApp();
    ~PcDesktopApp();
    PcDesktopApp(const PcDesktopApp&) = delete;
    PcDesktopApp& operator=(const PcDesktopApp&) = delete;
    bool Load(const std::vector<uint8_t>& source);
    void Draw(int width, int height, uint64_t milliseconds);
    void Key(uint16_t key);
    void Mouse(int x, int y, int buttons);

private:
    lua_State* state = nullptr;
    size_t allocated = 0;
    int engineCalls = 0;
    bool Call(int arguments);
    bool Function(const char* name);
    static void* Allocate(void* user, void* pointer, size_t oldSize, size_t newSize);
    static PcDesktopApp& Self(lua_State* state);
    static int Graphics(lua_State* state);
    static int Read(lua_State* state);
    static int Write(lua_State* state);
    static int Title(lua_State* state);
    static int Engine(lua_State* state);
};
