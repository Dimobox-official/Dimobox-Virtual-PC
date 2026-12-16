#include "PcDesktopWasm.h"
#include "PcDesktopApp.h"
#include "../third_party/wasm3/source/wasm3.h"

#include <algorithm>
#include <cstring>
#include <limits>

namespace
{
    bool SafePath(const std::string& path)
    {
        if (path.empty() || path.size() > 240 || path[0] == '/' || path[0] == '\\' ||
            path.find(':') != std::string::npos || path.find('\0') != std::string::npos) return false;
        std::string part;
        for (char c : path + '/')
        {
            if (c == '/' || c == '\\') { if (part == "..") return false; part.clear(); }
            else part += c;
        }
        return true;
    }

    // Все импорты используют одну проверку границ, в том числе для вложенных iovec.
    const void* Wasi(IM3Runtime runtime, IM3ImportContext context, uint64_t* stack, void* memory)
    {
        auto& app = *static_cast<PcDesktopWasm*>(m3_GetUserData(runtime));
        const char* name = static_cast<const char*>(context->userdata);
        size_t size = m3_GetMemorySizeAt(memory);
        auto* mem = static_cast<uint8_t*>(memory);
        auto range = [&](uint64_t offset, uint64_t length) { return offset <= size && length <= size - offset; };
        auto get32 = [&](uint32_t offset) { uint32_t v = 0; if (range(offset, 4)) std::memcpy(&v, mem + offset, 4); return v; };
        auto put32 = [&](uint32_t offset, uint32_t v) { if (!range(offset, 4)) return false; std::memcpy(mem + offset, &v, 4); return true; };
        auto put64 = [&](uint32_t offset, uint64_t v) { if (!range(offset, 8)) return false; std::memcpy(mem + offset, &v, 8); return true; };
        if (!std::strcmp(name, "proc_exit")) return "Application exited";
        auto* result = reinterpret_cast<uint32_t*>(stack++);
        *result = 0;
        auto arg = [&](int n) { return (uint32_t)stack[n]; };
        auto fail = [&](uint32_t code) -> const void* { *result = code; return nullptr; };
        auto path = [&](uint32_t offset, uint32_t length) { return range(offset, length) && length <= 240 ? std::string(reinterpret_cast<char*>(mem + offset), length) : std::string(); };
        if (!std::strcmp(name, "args_sizes_get") || !std::strcmp(name, "environ_sizes_get"))
            return put32(arg(0), 0) && put32(arg(1), 0) ? nullptr : fail(21);
        if (!std::strcmp(name, "args_get") || !std::strcmp(name, "environ_get") || !std::strcmp(name, "sched_yield")) return nullptr;
        if (!std::strcmp(name, "fd_prestat_get"))
        {
            if (arg(0) != 3) return fail(8);
            return put32(arg(1), 0) && put32(arg(1) + 4, 1) ? nullptr : fail(21);
        }
        if (!std::strcmp(name, "fd_prestat_dir_name"))
        {
            if (arg(0) != 3) return fail(8);
            if (!range(arg(1), arg(2)) || arg(2) < 1) return fail(21);
            mem[arg(1)] = '.';
            return nullptr;
        }
        if (!std::strcmp(name, "clock_time_get")) return put64(arg(2), (uint64_t)app.ticks * 1000000) ? nullptr : fail(21);
        if (!std::strcmp(name, "random_get"))
        {
            if (!range(arg(0), arg(1))) return fail(21);
            uint32_t seed = app.ticks + 1;
            for (uint32_t i = 0; i < arg(1); i++) { seed = seed * 1664525 + 1013904223; mem[arg(0) + i] = (uint8_t)(seed >> 24); }
            return nullptr;
        }
        if (!std::strcmp(name, "path_open"))
        {
            if (arg(0) != 3 || app.files.size() >= 32) return fail(8);
            std::string p = path(arg(2), arg(3));
            if (p.rfind("./", 0) == 0) p.erase(0, 2);
            if (!SafePath(p) || !range(arg(8), 4)) return fail(63);
            PcDesktopWasm::File file;
            file.name = p;
            file.writable = (stack[5] & 64) != 0;
            bool exists = app.owner.read && app.owner.read(p, file.bytes);
            if (!exists && !(arg(4) & 1)) return fail(44);
            if (file.bytes.size() > 32 * 1024 * 1024) return fail(27);
            size_t total = file.bytes.size();
            for (const auto& item : app.files) total += item.second.bytes.size();
            if (total > 64 * 1024 * 1024) return fail(27);
            if (arg(4) & 8) file.bytes.clear();
            uint32_t fd = app.nextFd++;
            app.files.emplace(fd, std::move(file));
            put32(arg(8), fd);
            return nullptr;
        }
        if (!std::strcmp(name, "path_filestat_get"))
        {
            if (arg(0) != 3 || !range(arg(4), 64)) return fail(8);
            std::string p = path(arg(2), arg(3));
            if (p.rfind("./", 0) == 0) p.erase(0, 2);
            std::vector<uint8_t> bytes;
            bool dir = p == ".";
            if (!dir && (!SafePath(p) || !app.owner.read || !app.owner.read(p, bytes))) return fail(44);
            std::memset(mem + arg(4), 0, 64);
            mem[arg(4) + 16] = dir ? 3 : 4;
            put64(arg(4) + 24, 1); put64(arg(4) + 32, bytes.size());
            return nullptr;
        }
        uint32_t fd = arg(0);
        auto it = app.files.find(fd);
        if (!std::strcmp(name, "fd_fdstat_get"))
        {
            if (fd > 3 && it == app.files.end()) return fail(8);
            if (!range(arg(1), 24)) return fail(21);
            std::memset(mem + arg(1), 0, 24); mem[arg(1)] = fd == 3 ? 3 : fd < 3 ? 2 : 4;
            put64(arg(1) + 8, std::numeric_limits<uint64_t>::max()); put64(arg(1) + 16, std::numeric_limits<uint64_t>::max());
            return nullptr;
        }
        if (!std::strcmp(name, "fd_fdstat_set_flags")) return nullptr;
        if (!std::strcmp(name, "fd_write") || !std::strcmp(name, "fd_read"))
        {
            bool writing = !std::strcmp(name, "fd_write");
            uint32_t count = arg(2), total = 0;
            if (count > 1024 || !range(arg(1), (uint64_t)count * 8) || !range(arg(3), 4)) return fail(21);
            if (fd > 2 && it == app.files.end()) return fail(8);
            for (uint32_t i = 0; i < count; i++)
            {
                uint32_t ptr = get32(arg(1) + i * 8), length = get32(arg(1) + i * 8 + 4);
                if (!range(ptr, length)) return fail(21);
                if (fd <= 2)
                {
                    if (writing)
                    {
                        app.log.append(reinterpret_cast<const char*>(mem + ptr), std::min<uint32_t>(length, 4096));
                        if (app.log.size() > 4096) app.log.erase(0, app.log.size() - 4096);
                        total += length;
                    }
                    continue;
                }
                auto& file = it->second;
                if (writing)
                {
                    if (!file.writable || length > 32 * 1024 * 1024 || file.position > 32 * 1024 * 1024 - length) return fail(63);
                    if (file.bytes.size() < file.position + length) file.bytes.resize(file.position + length);
                    std::memcpy(file.bytes.data() + file.position, mem + ptr, length);
                }
                else
                {
                    length = (uint32_t)std::min<size_t>(length, file.bytes.size() - std::min(file.position, file.bytes.size()));
                    if (length) std::memcpy(mem + ptr, file.bytes.data() + file.position, length);
                }
                file.position += length; total += length;
            }
            put32(arg(3), total);
            return nullptr;
        }
        if (it == app.files.end()) return fail(8);
        auto& file = it->second;
        if (!std::strcmp(name, "fd_close") || !std::strcmp(name, "fd_sync") || !std::strcmp(name, "fd_datasync"))
        {
            if (file.writable && (!app.owner.write || !app.owner.write(file.name, file.bytes))) return fail(29);
            if (!std::strcmp(name, "fd_close")) app.files.erase(it);
            return nullptr;
        }
        if (!std::strcmp(name, "fd_seek"))
        {
            int64_t offset = (int64_t)stack[1];
            int64_t base = arg(2) == 0 ? 0 : arg(2) == 1 ? (int64_t)file.position : (int64_t)file.bytes.size();
            if (arg(2) > 2 || offset < -base || offset > 32 * 1024 * 1024 - base) return fail(28);
            file.position = (size_t)(base + offset);
            return put64(arg(3), file.position) ? nullptr : fail(21);
        }
        if (!std::strcmp(name, "fd_tell")) return put64(arg(1), file.position) ? nullptr : fail(21);
        if (!std::strcmp(name, "fd_filestat_get"))
        {
            if (!range(arg(1), 64)) return fail(21);
            std::memset(mem + arg(1), 0, 64); mem[arg(1) + 16] = 4;
            put64(arg(1) + 24, 1); put64(arg(1) + 32, file.bytes.size());
            return nullptr;
        }
        return fail(52);
    }
}

PcDesktopWasm::PcDesktopWasm(PcDesktopApp& app) : owner(app) {}
PcDesktopWasm::~PcDesktopWasm()
{
    if (runtime) m3_FreeRuntime(runtime);
    if (environment) m3_FreeEnvironment(environment);
}

bool PcDesktopWasm::Call(const char* name, const std::vector<uint32_t>& args)
{
    IM3Function function = nullptr;
    M3Result result = m3_FindFunction(&function, runtime, name);
    if (!result) result = m3_SetResourceLimit(runtime, c_m3Limit_GasUnits, 1000000000000ull);
    std::vector<const void*> pointers;
    for (const auto& value : args) pointers.push_back(&value);
    if (!result) result = m3_Call(function, (uint32_t)pointers.size(), pointers.data());
    if (result)
    {
        M3ErrorInfo info{};
        m3_GetErrorInfo(runtime, &info);
        error = result;
        if (info.function) error += std::string(" in ") + m3_GetFunctionName(info.function);
        if (info.message) error += std::string(" : ") + info.message;
        if (!log.empty()) error += "\n" + log;
    }
    return !result;
}

bool PcDesktopWasm::Load(const std::string& name)
{
    if (!SafePath(name) || !owner.read || !owner.read(name, code) || code.empty() || code.size() > 16 * 1024 * 1024)
    { error = "Cannot read WASM module"; return false; }
    environment = m3_NewEnvironment();
    if (!environment) { error = "Cannot create WASM environment"; return false; }
    runtime = m3_NewRuntime(environment, 1024 * 1024, this);
    if (!runtime) { error = "Cannot create WASM runtime"; return false; }
    m3_SetResourceLimit(runtime, c_m3Limit_MemoryBytes, 64 * 1024 * 1024);
    m3_SetResourceLimit(runtime, c_m3Limit_GasUnits, 1000000000000ull);
    M3Result result = m3_ParseModule(environment, &module, code.data(), (uint32_t)code.size());
    if (!result)
    {
        result = m3_LoadModule(runtime, module);
        if (result) { m3_FreeModule(module); module = nullptr; }
    }
    if (result) { error = result; return false; }
    const std::pair<const char*, const char*> imports[] = {
        { "args_sizes_get", "i(ii)" }, { "args_get", "i(ii)" }, { "environ_sizes_get", "i(ii)" }, { "environ_get", "i(ii)" },
        { "fd_prestat_get", "i(ii)" }, { "fd_prestat_dir_name", "i(iii)" }, { "fd_fdstat_get", "i(ii)" },
        { "fd_fdstat_set_flags", "i(ii)" }, { "fd_filestat_get", "i(ii)" }, { "path_filestat_get", "i(iiiii)" },
        { "path_open", "i(iiiiiIIii)" }, { "fd_close", "i(i)" }, { "fd_read", "i(iiii)" }, { "fd_write", "i(iiii)" },
        { "fd_seek", "i(iIii)" }, { "fd_tell", "i(ii)" }, { "fd_sync", "i(i)" }, { "fd_datasync", "i(i)" },
        { "path_create_directory", "i(iii)" }, { "path_remove_directory", "i(iii)" }, { "path_unlink_file", "i(iii)" }, { "path_rename", "i(iiiiii)" },
        { "clock_time_get", "i(iIi)" }, { "random_get", "i(ii)" }, { "sched_yield", "i()" }, { "proc_exit", "v(i)" }
    };
    for (const auto& item : imports)
    {
        result = m3_LinkRawFunctionEx(module, "wasi_snapshot_preview1", item.first, item.second, Wasi, (void*)item.first);
        if (result && result != m3Err_functionLookupFailed) { error = result; return false; }
    }
    // WASI reactor: конструкторы библиотеки выполняются до входа приложения.
    if (!Call("_initialize")) return false;
    if (!Call("dimo_init")) return false;
    for (const auto& item : { std::pair<const char*, int*>{ "dimo_width", &width }, { "dimo_height", &height } })
    {
        IM3Function fn = nullptr;
        if (!m3_FindFunction(&fn, runtime, item.first))
        {
            uint32_t value = 0;
            M3Result r = m3_CallV(fn);
            if (!r) r = m3_GetResultsV(fn, &value);
            if (r || value == 0 || value > 1024) { error = "Invalid engine dimensions"; return false; }
            *item.second = (int)value;
        }
    }
    return true;
}

bool PcDesktopWasm::Frame(uint32_t milliseconds)
{
    ticks = milliseconds;
    if (!error.empty() || !Call("dimo_frame", { milliseconds })) return false;
    IM3Function function = nullptr;
    M3Result result = m3_FindFunction(&function, runtime, "dimo_pixels");
    if (!result) result = m3_CallV(function);
    uint32_t offset = 0;
    if (!result) result = m3_GetResultsV(function, &offset);
    size_t size = 0;
    auto* memory = m3_GetMemory(module, &size, 0);
    size_t bytes = (size_t)width * height * 4;
    if (result || !memory || offset > size || bytes > size - offset)
    { error = result ? result : "Invalid application framebuffer"; return false; }
    pixels.resize((size_t)width * height);
    std::memcpy(pixels.data(), memory + offset, bytes);
    return true;
}

void PcDesktopWasm::Key(uint32_t ascii, uint32_t scan)
{
    if (error.empty()) Call("dimo_key", { ascii, scan });
}
