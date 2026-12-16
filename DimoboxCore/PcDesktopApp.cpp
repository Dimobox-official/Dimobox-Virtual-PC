#include "PcDesktopApp.h"
#include "PcDesktopWasm.h"
#include "PcDesktopGpu.h"

extern "C"
{
#include "../third_party/lua/src/lua.h"
#include "../third_party/lua/src/lauxlib.h"
#include "../third_party/lua/src/lualib.h"
}

#include <algorithm>
#include <cstdlib>

namespace
{
    constexpr size_t MemoryLimit = 32 * 1024 * 1024;

    bool LocalPath(const std::string& path)
    {
        if (path.empty() || path.size() > 240 || path.front() == '/' || path.front() == '\\' ||
            path.find(':') != std::string::npos || path.find('\0') != std::string::npos)
        {
            return false;
        }
        std::string part;
        for (char ch : path + '/')
        {
            if (ch == '/' || ch == '\\')
            {
                if (part == "..") return false;
                part.clear();
            }
            else part += ch;
        }
        return true;
    }
}

void* PcDesktopApp::Allocate(void* user, void* pointer, size_t oldSize, size_t newSize)
{
    auto& app = *static_cast<PcDesktopApp*>(user);
    if (!pointer) oldSize = 0; // Lua передаёт тип объекта вместо старого размера.
    if (!newSize)
    {
        app.allocated -= oldSize;
        std::free(pointer);
        return nullptr;
    }
    if (newSize > MemoryLimit || app.allocated - oldSize > MemoryLimit - newSize) return nullptr;
    void* result = std::realloc(pointer, newSize);
    if (result) app.allocated = app.allocated - oldSize + newSize;
    return result;
}

PcDesktopApp& PcDesktopApp::Self(lua_State* state)
{
    return **static_cast<PcDesktopApp**>(lua_getextraspace(state));
}

PcDesktopApp::PcDesktopApp()
{
    state = lua_newstate(Allocate, this);
    if (!state)
    {
        error = "Cannot create application runtime";
        return;
    }
    *static_cast<PcDesktopApp**>(lua_getextraspace(state)) = this;
    const luaL_Reg libraries[] = {
        { "_G", luaopen_base }, { "math", luaopen_math }, { "string", luaopen_string },
        { "table", luaopen_table }, { "utf8", luaopen_utf8 }, { nullptr, nullptr }
    };
    for (const auto* lib = libraries; lib->name; lib++)
    {
        luaL_requiref(state, lib->name, lib->func, 1);
        lua_pop(state, 1);
    }
    for (const char* name : { "dofile", "loadfile", "load", "print", "pcall", "xpcall" })
    {
        lua_pushnil(state);
        lua_setglobal(state, name);
    }
    lua_newtable(state);
    for (const char* name : { "clear", "rect", "line", "text", "gpu_triangle", "gpu_present" })
    {
        lua_pushstring(state, name);
        lua_pushcclosure(state, Graphics, 1);
        lua_setfield(state, -2, name);
    }
    lua_pushcfunction(state, Read); lua_setfield(state, -2, "read");
    lua_pushcfunction(state, Write); lua_setfield(state, -2, "write");
    lua_pushcfunction(state, Title); lua_setfield(state, -2, "title");
    lua_pushcfunction(state, [](lua_State* s) -> int { Self(s).wantsText = lua_toboolean(s, 1) != 0; return 0; });
    lua_setfield(state, -2, "keyboard");
    lua_pushinteger(state, 1); lua_setfield(state, -2, "version");
    for (const char* name : { "engine_load", "engine_frame", "engine_key" })
    {
        lua_pushstring(state, name);
        lua_pushcclosure(state, Engine, 1);
        lua_setfield(state, -2, name);
    }
    lua_setglobal(state, "dimo");
}

PcDesktopApp::~PcDesktopApp()
{
    if (state) lua_close(state);
}

bool PcDesktopApp::Call(int arguments)
{
    engineCalls = 0;
    // Бюджет действует на весь вызов, включая вложенные функции.
    lua_sethook(state, [](lua_State* s, lua_Debug*) { luaL_error(s, "Application instruction limit exceeded"); }, LUA_MASKCOUNT, 10000000);
    int result = lua_pcall(state, arguments, 0, 0);
    lua_sethook(state, nullptr, 0, 0);
    if (result != LUA_OK)
    {
        const char* message = lua_tostring(state, -1);
        error = message ? std::string(message).substr(0, 512) : "Application error";
        lua_pop(state, 1);
        return false;
    }
    return true;
}

bool PcDesktopApp::Load(const std::vector<uint8_t>& source)
{
    if (!state || !error.empty()) return false;
    if (source.empty() || source.size() > 1024 * 1024)
    {
        error = "Application source must be between 1 byte and 1 MB";
        return false;
    }
    if (luaL_loadbufferx(state, reinterpret_cast<const char*>(source.data()), source.size(), "application", "t") != LUA_OK)
    {
        const char* message = lua_tostring(state, -1);
        error = message ? message : "Invalid application";
        lua_pop(state, 1);
        return false;
    }
    return Call(0) && error.empty();
}

bool PcDesktopApp::Function(const char* name)
{
    if (!state || !error.empty()) return false;
    lua_getglobal(state, name);
    if (!lua_isfunction(state, -1))
    {
        lua_pop(state, 1);
        return false;
    }
    return true;
}

void PcDesktopApp::Draw(int width, int height, uint64_t milliseconds)
{
    commands.clear();
    if (!Function("draw")) return;
    lua_pushinteger(state, width);
    lua_pushinteger(state, height);
    lua_pushinteger(state, (lua_Integer)milliseconds);
    Call(3);
}

void PcDesktopApp::Key(uint16_t key)
{
    if (!Function("key")) return;
    lua_pushinteger(state, key & 255);
    lua_pushinteger(state, key >> 8);
    Call(2);
}

void PcDesktopApp::Mouse(int x, int y, int buttons)
{
    if (!Function("mouse")) return;
    lua_pushinteger(state, x); lua_pushinteger(state, y); lua_pushinteger(state, buttons);
    Call(3);
}

int PcDesktopApp::Graphics(lua_State* state)
{
    auto& app = Self(state);
    if (app.commands.size() >= 8192) return luaL_error(state, "Too many drawing commands");
    std::string name = lua_tostring(state, lua_upvalueindex(1));
    Command cmd{};
    cmd.kind = name == "clear" ? 0 : name == "rect" ? 1 : name == "line" ? 2 : 3;
    auto number = [&](int index) { return (int)std::clamp<lua_Integer>(luaL_checkinteger(state, index), -32768, 32767); };
    if (name == "gpu_triangle")
    {
        cmd.kind = 5;
        cmd.x = number(1); cmd.y = number(2); cmd.w = number(3); cmd.h = number(4);
        cmd.x2 = number(5); cmd.y2 = number(6); cmd.color = (uint32_t)luaL_checkinteger(state, 7) | 0xFF000000u;
    }
    else if (name == "gpu_present") cmd.kind = 6;
    else if (cmd.kind == 0) cmd.color = (uint32_t)luaL_checkinteger(state, 1) & 0xFFFFFF;
    else
    {
        cmd.x = number(1); cmd.y = number(2);
        if (cmd.kind == 3)
        {
            size_t length = 0;
            const char* value = luaL_checklstring(state, 3, &length);
            if (length > 4096) return luaL_error(state, "Text is too long");
            cmd.text.assign(value, length);
            cmd.color = (uint32_t)luaL_optinteger(state, 4, 0xFFFFFF) & 0xFFFFFF;
        }
        else
        {
            cmd.w = number(3); cmd.h = number(4);
            cmd.color = (uint32_t)luaL_checkinteger(state, 5) & 0xFFFFFF;
        }
    }
    app.commands.push_back(std::move(cmd));
    return 0;
}

int PcDesktopApp::Read(lua_State* state)
{
    auto& app = Self(state);
    size_t length;
    const char* value = luaL_checklstring(state, 1, &length);
    std::string path(value, length);
    std::vector<uint8_t> data;
    if (!LocalPath(path) || !app.read || !app.read(path, data) || data.size() > 16 * 1024 * 1024)
    {
        lua_pushnil(state);
        return 1;
    }
    lua_pushlstring(state, reinterpret_cast<const char*>(data.data()), data.size());
    return 1;
}

int PcDesktopApp::Write(lua_State* state)
{
    auto& app = Self(state);
    size_t pathLength, length;
    const char* pathValue = luaL_checklstring(state, 1, &pathLength);
    const char* data = luaL_checklstring(state, 2, &length);
    std::string path(pathValue, pathLength);
    bool ok = false;
    if (LocalPath(path) && length <= 16 * 1024 * 1024 && app.write)
    {
        std::vector<uint8_t> bytes(data, data + length);
        ok = app.write(path, bytes);
    }
    lua_pushboolean(state, ok);
    return 1;
}

int PcDesktopApp::Title(lua_State* state)
{
    size_t length;
    const char* text = luaL_checklstring(state, 1, &length);
    Self(state).title.assign(text, std::min<size_t>(length, 80));
    return 0;
}

int PcDesktopApp::Engine(lua_State* state)
{
    auto& app = Self(state);
    std::string name = lua_tostring(state, lua_upvalueindex(1));
    if (name == "engine_load")
    {
        const char* moduleName = luaL_checkstring(state, 1);
        if (app.wasm) { app.error = "An engine module is already loaded"; return 0; }
        app.wasm = std::make_unique<PcDesktopWasm>(app);
        bool ok = app.wasm->Load(moduleName);
        if (!ok) app.error = app.wasm->error;
        lua_pushboolean(state, ok);
        return 1;
    }
    if (!app.wasm) return luaL_error(state, "No engine module loaded");
    if (name == "engine_frame")
    {
        uint32_t ticks = (uint32_t)luaL_checkinteger(state, 1);
        if (++app.engineCalls > 2) { app.error = "Engine frame limit exceeded"; return 0; }
        if (!app.wasm->Frame(ticks)) app.error = app.wasm->error;
        else if (app.commands.size() < 8192) app.commands.push_back({ 4, 0, 0, 0, 0, 0, {} });
    }
    else
    {
        uint32_t ascii = (uint32_t)luaL_checkinteger(state, 1), scan = (uint32_t)luaL_checkinteger(state, 2);
        app.wasm->Key(ascii, scan);
        if (!app.wasm->error.empty()) app.error = app.wasm->error;
    }
    return 0;
}
