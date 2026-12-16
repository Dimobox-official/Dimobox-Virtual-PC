#include "PcTap.h"
#include "PcNetworkConfig.h"
#include <array>
#ifdef _WIN32
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winioctl.h>
#pragma comment(lib,"advapi32.lib")
#endif

struct PcTap::Impl
{
#ifdef _WIN32
    HANDLE device = INVALID_HANDLE_VALUE;
    OVERLAPPED read{}, write{};
    bool reading = false, writing = false;
    std::array<uint8_t, 65536> buffer{};
    std::deque<std::vector<uint8_t>> outgoing;
    ~Impl()
    {
        if (device != INVALID_HANDLE_VALUE)
        {
            CancelIoEx(device, nullptr);
            DWORD count = 0;
            if (reading) GetOverlappedResult(device, &read, &count, TRUE);
            if (writing) GetOverlappedResult(device, &write, &count, TRUE);
            CloseHandle(device);
        }
        if (read.hEvent) CloseHandle(read.hEvent);
        if (write.hEvent) CloseHandle(write.hEvent);
    }
#endif
};
PcTap::PcTap() : impl(std::make_unique<Impl>()) {}
PcTap::~PcTap() = default;

std::vector<PcTapAdapter> PcTapAdapters()
{
    std::vector<PcTapAdapter> result;
#ifdef _WIN32
    HKEY adapters = nullptr;
    const char* base = "SYSTEM\\CurrentControlSet\\Control\\Class\\{4D36E972-E325-11CE-BFC1-08002BE10318}";
    if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, base, 0, KEY_READ, &adapters) != ERROR_SUCCESS) return result;
    for (DWORD i = 0; ; i++)
    {
        char key[256]; DWORD length = sizeof(key);
        if (RegEnumKeyExA(adapters, i, key, &length, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) break;
        HKEY adapter = nullptr;
        if (RegOpenKeyExA(adapters, key, 0, KEY_READ, &adapter) != ERROR_SUCCESS) continue;
        char component[256]{}, id[256]{}, name[512]{};
        DWORD size = sizeof(component);
        RegGetValueA(adapter, nullptr, "ComponentId", RRF_RT_REG_SZ, nullptr, component, &size);
        size = sizeof(id); RegGetValueA(adapter, nullptr, "NetCfgInstanceId", RRF_RT_REG_SZ, nullptr, id, &size);
        size = sizeof(name); RegGetValueA(adapter, nullptr, "DriverDesc", RRF_RT_REG_SZ, nullptr, name, &size);
        RegCloseKey(adapter);
        if (std::string(component).find("tap0901") != std::string::npos && *id) result.push_back({id, *name ? name : id});
    }
    RegCloseKey(adapters);
#endif
    return result;
}

bool PcTap::Open(const std::string& id, std::string& error)
{
    std::string validation;
    if (!PcValidateNetwork("tap", "", "127.0.0.1", "", id, validation)) { error = validation; return false; }
#ifdef _WIN32
    std::string path = "\\\\.\\Global\\" + id + ".tap";
    impl->device = CreateFileA(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
    if (impl->device == INVALID_HANDLE_VALUE) { error = "TAP: не удалось открыть адаптер, код " + std::to_string(GetLastError()); return false; }
    impl->read.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    impl->write.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    ULONG on = 1; DWORD count = 0;
    // Публичный интерфейс драйвера TAP-Windows: запрос 6 меняет состояние кабеля.
    OVERLAPPED ctl{}; ctl.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    bool ok = ctl.hEvent && DeviceIoControl(impl->device, CTL_CODE(FILE_DEVICE_UNKNOWN, 6, METHOD_BUFFERED, FILE_ANY_ACCESS),
        &on, sizeof(on), &on, sizeof(on), &count, &ctl);
    if (!ok && GetLastError() == ERROR_IO_PENDING) ok = GetOverlappedResult(impl->device, &ctl, &count, TRUE) != 0;
    if (ctl.hEvent) CloseHandle(ctl.hEvent);
    if (!ok || !impl->read.hEvent || !impl->write.hEvent) { error = "Не удалось включить TAP"; return false; }
    return true;
#else
    error = "TAP доступен только в версии для Windows";
    return false;
#endif
}

void PcTap::Send(const uint8_t* bytes, size_t size)
{
#ifdef _WIN32
    if (impl->device != INVALID_HANDLE_VALUE && size >= 14 && size <= 65536 && impl->outgoing.size() < 64)
        impl->outgoing.emplace_back(bytes, bytes + size);
#endif
}

void PcTap::Poll(std::deque<std::vector<uint8_t>>& incoming)
{
#ifdef _WIN32
    auto& s = *impl;
    if (s.device == INVALID_HANDLE_VALUE) return;
    DWORD count = 0;
    if (s.writing && GetOverlappedResult(s.device, &s.write, &count, FALSE)) { s.writing = false; s.outgoing.pop_front(); }
    if (s.reading && GetOverlappedResult(s.device, &s.read, &count, FALSE))
    {
        s.reading = false;
        if (count >= 14 && incoming.size() < 256) incoming.emplace_back(s.buffer.begin(), s.buffer.begin() + count);
    }
    if (!s.reading && incoming.size() < 256)
    {
        ResetEvent(s.read.hEvent);
        if (ReadFile(s.device, s.buffer.data(), (DWORD)s.buffer.size(), &count, &s.read))
        { if (count >= 14) incoming.emplace_back(s.buffer.begin(), s.buffer.begin() + count); }
        else s.reading = GetLastError() == ERROR_IO_PENDING;
    }
    if (!s.writing && !s.outgoing.empty())
    {
        ResetEvent(s.write.hEvent);
        auto& bytes = s.outgoing.front();
        if (WriteFile(s.device, bytes.data(), (DWORD)bytes.size(), &count, &s.write)) s.outgoing.pop_front();
        else if (GetLastError() == ERROR_IO_PENDING) s.writing = true;
        else s.outgoing.pop_front();
    }
#endif
}
