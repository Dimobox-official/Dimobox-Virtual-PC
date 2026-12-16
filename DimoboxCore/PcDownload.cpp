#include "PcDownload.h"
#include "../third_party/picosha2/picosha2.h"
#include <atomic>
#include <array>
#include <filesystem>
#include <fstream>

#ifdef _WIN32
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winhttp.h>
#pragma comment(lib, "winhttp.lib")
#endif

namespace
{
    std::atomic<PcDownloadHook> downloadHook{ nullptr };
    std::filesystem::path Path(const std::string& s)
    { return std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(s.data()), s.size())); }
}

void PcSetDownloadHook(PcDownloadHook hook) { downloadHook = hook; }

std::string PcFileSha256(const std::string& path)
{
    std::ifstream input(Path(path), std::ios::binary);
    if (!input) return {};
    std::array<unsigned char, 32> bytes{};
    picosha2::hash256(input, bytes.begin(), bytes.end());
    return picosha2::bytes_to_hex_string(bytes.begin(), bytes.end());
}

bool PcDownloadFile(const std::string& url, const std::string& path, uint64_t limit,
    const PcDownloadProgress& progress, std::string& error)
{
    if (url.rfind("https://", 0) != 0 || limit == 0 || limit > 512ull * 1024 * 1024)
    { error = "Invalid download URL or size"; return false; }
    if (auto hook = downloadHook.load()) return hook(url, path, limit, progress, error);
#ifdef _WIN32
    int length = MultiByteToWideChar(CP_UTF8, 0, url.data(), (int)url.size(), nullptr, 0);
    std::wstring source((size_t)length, L' ');
    MultiByteToWideChar(CP_UTF8, 0, url.data(), (int)url.size(), source.data(), length);
    URL_COMPONENTS parts{}; parts.dwStructSize = sizeof(parts);
    parts.dwHostNameLength = parts.dwUrlPathLength = parts.dwExtraInfoLength = (DWORD)-1;
    if (!WinHttpCrackUrl(source.c_str(), 0, 0, &parts)) { error = "Invalid URL"; return false; }
    std::wstring host(parts.lpszHostName, parts.dwHostNameLength);
    std::wstring object(parts.lpszUrlPath, parts.dwUrlPathLength);
    if (parts.dwExtraInfoLength) object.append(parts.lpszExtraInfo, parts.dwExtraInfoLength);
    struct Handle { HINTERNET value = nullptr; ~Handle() { if (value) WinHttpCloseHandle(value); } };
    Handle session{ WinHttpOpen(L"DimoboxAppStore/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, nullptr, nullptr, 0) };
    if (!session.value) { error = "Cannot initialize HTTPS"; return false; }
    WinHttpSetTimeouts(session.value, 10000, 10000, 15000, 15000);
    Handle connection{ WinHttpConnect(session.value, host.c_str(), parts.nPort, 0) };
    Handle request{ connection.value ? WinHttpOpenRequest(connection.value, L"GET", object.c_str(), nullptr,
        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE) : nullptr };
    if (!request.value || !WinHttpSendRequest(request.value, nullptr, 0, nullptr, 0, 0, 0) || !WinHttpReceiveResponse(request.value, nullptr))
    { error = "HTTPS download failed"; return false; }
    DWORD status = 0, size = sizeof(status);
    WinHttpQueryHeaders(request.value, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
        WINHTTP_HEADER_NAME_BY_INDEX, &status, &size, WINHTTP_NO_HEADER_INDEX);
    if (status != 200) { error = "HTTP " + std::to_string(status); return false; }
    std::ofstream output(Path(path), std::ios::binary | std::ios::trunc);
    if (!output) { error = "Cannot write download file"; return false; }
    uint64_t total = 0;
    std::array<char, 65536> buffer{};
    for (;;)
    {
        DWORD received = 0;
        if (!WinHttpReadData(request.value, buffer.data(), (DWORD)buffer.size(), &received))
        { error = "Download interrupted"; return false; }
        if (!received) break;
        if (received > limit - total) { error = "Download exceeds its declared size"; return false; }
        output.write(buffer.data(), received);
        if (!output) { error = "Cannot write download file"; return false; }
        total += received;
        if (progress && !progress(total, limit)) { error = "Cancelled"; return false; }
    }
    output.close();
    if (!output) { error = "Cannot finish download"; return false; }
    return true;
#else
    error = "HTTPS download is unavailable on this host";
    return false;
#endif
}
