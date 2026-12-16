#include "PcHttp.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstring>
#include <vector>

#ifdef _WIN32
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winhttp.h>
#pragma comment(lib, "winhttp.lib")
#else
#include <netdb.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#endif


namespace
{
    const size_t MaxBody = 4 * 1024 * 1024;

    std::atomic<PcHttpHook> gHook{ nullptr };

#ifdef _WIN32
    std::wstring Wide(const std::string& s)
    {
        int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
        std::wstring w(n > 0 ? n - 1 : 0, L'\0');

        if (n > 1)
        {
            MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, w.data(), n);
        }

        return w;
    }

    std::string Narrow(const std::wstring& w)
    {
        int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
        std::string s(n > 0 ? n - 1 : 0, '\0');

        if (n > 1)
        {
            WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, s.data(), n, nullptr, nullptr);
        }

        return s;
    }
#endif
}


void PcHttpSetHook(PcHttpHook hook)
{
    gHook.store(hook);
}


// адрес для строки запроса: пробелы, не-ASCII и запрещённые символы -> %XX (иначе nginx отвечает 400 Bad Request);
// уже закодированное (%D0...) и служебные символы адреса не меняются
static std::string SafeUrl(const std::string& url)
{
    static const char* hex = "0123456789ABCDEF";
    std::string out;

    for (unsigned char c : url)
    {
        if (c <= 0x20 || c >= 0x7F || c == '"' || c == '<' || c == '>' || c == '\\' || c == '^' || c == '`' || c == '{' || c == '|' || c == '}')
        {
            out += '%';
            out += hex[c >> 4];
            out += hex[c & 15];
        }
        else
        {
            out += (char)c;
        }
    }

    return out;
}


PcHttpResult PcHttpGet(const std::string& source)
{
    PcHttpResult r;

    // Обработчик может смениться, пока браузер загружает страницу в другом потоке.
    PcHttpHook hook = gHook.load();

    if (hook)
    {
        std::string url = source.find("://") == std::string::npos ? "http://" + source : source;

        r.url = url;

        if (hook(url, r))
        {
            return r;
        }
    }

    std::string url = SafeUrl(source);

    if (url.find("://") == std::string::npos)
    {
        url = "http://" + url;
    }

    r.url = url;

#ifdef _WIN32
    std::wstring wurl = Wide(url);

    URL_COMPONENTS parts = {};
    wchar_t host[256] = {};
    wchar_t path[2048] = {};

    parts.dwStructSize = sizeof(parts);
    parts.lpszHostName = host;
    parts.dwHostNameLength = 255;
    parts.lpszUrlPath = path;
    parts.dwUrlPathLength = 2047;
    parts.dwExtraInfoLength = (DWORD)-1;

    if (!WinHttpCrackUrl(wurl.c_str(), 0, 0, &parts))
    {
        r.error = "Bad address";
        return r;
    }

    std::wstring fullPath = std::wstring(path) + (parts.lpszExtraInfo ? std::wstring(parts.lpszExtraInfo, parts.dwExtraInfoLength) : L"");

    if (fullPath.empty())
    {
        fullPath = L"/";
    }

    HINTERNET session = WinHttpOpen(L"DimoboxBrowser/1.0 (Dimobox Core)", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
        WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);

    if (!session)
    {
        session = WinHttpOpen(L"DimoboxBrowser/1.0 (Dimobox Core)", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
            WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    }

    if (!session)
    {
        r.error = "WinHTTP is not available";
        return r;
    }

    WinHttpSetTimeouts(session, 8000, 8000, 10000, 15000);

    DWORD decompress = WINHTTP_DECOMPRESSION_FLAG_ALL;
    WinHttpSetOption(session, WINHTTP_OPTION_DECOMPRESSION, &decompress, sizeof(decompress));

    HINTERNET connect = WinHttpConnect(session, host, parts.nPort, 0);
    HINTERNET request = connect ? WinHttpOpenRequest(connect, L"GET", fullPath.c_str(), nullptr, WINHTTP_NO_REFERER,
        WINHTTP_DEFAULT_ACCEPT_TYPES, parts.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0) : nullptr;

    bool sent = request &&
        WinHttpSendRequest(request, L"Accept: text/html,text/plain,*/*\r\nAccept-Language: ru,en;q=0.8\r\n", (DWORD)-1L,
            WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
        WinHttpReceiveResponse(request, nullptr);

    if (!sent)
    {
        r.error = "Connection failed (error " + std::to_string(GetLastError()) + ")";
    }
    else
    {
        DWORD status = 0, size = sizeof(status);

        WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &status, &size, WINHTTP_NO_HEADER_INDEX);
        r.status = (int)status;

        wchar_t type[256] = {};
        size = sizeof(type);

        if (WinHttpQueryHeaders(request, WINHTTP_QUERY_CONTENT_TYPE, WINHTTP_HEADER_NAME_BY_INDEX, type, &size, WINHTTP_NO_HEADER_INDEX))
        {
            r.contentType = Narrow(type);
        }

        wchar_t finalUrl[2048] = {};
        size = sizeof(finalUrl);

        if (WinHttpQueryOption(request, WINHTTP_OPTION_URL, finalUrl, &size))
        {
            r.url = Narrow(finalUrl);
        }

        for (;;)
        {
            DWORD available = 0;

            if (!WinHttpQueryDataAvailable(request, &available) || available == 0)
            {
                break;
            }

            size_t at = r.body.size();

            r.body.resize(at + available);

            DWORD got = 0;

            WinHttpReadData(request, r.body.data() + at, available, &got);
            r.body.resize(at + got);

            if (r.body.size() > MaxBody)
            {
                break;
            }
        }

        r.ok = true;
    }

    if (request) WinHttpCloseHandle(request);
    if (connect) WinHttpCloseHandle(connect);
    WinHttpCloseHandle(session);

    return r;
#else
    for (int redirects = 0; redirects < 5; redirects++)
    {
        if (url.rfind("https://", 0) == 0)
        {
            r.error = "HTTPS is not supported on this system yet (use http://)";
            return r;
        }

        std::string rest = url.substr(url.find("://") + 3);
        size_t slash = rest.find('/');
        std::string hostPort = rest.substr(0, slash);
        std::string path = slash == std::string::npos ? "/" : rest.substr(slash);
        std::string port = "80";
        size_t colon = hostPort.find(':');

        if (colon != std::string::npos)
        {
            port = hostPort.substr(colon + 1);
            hostPort = hostPort.substr(0, colon);
        }

        addrinfo hints = {}, *list = nullptr;

        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;

        if (getaddrinfo(hostPort.c_str(), port.c_str(), &hints, &list) != 0 || !list)
        {
            r.error = "Host not found";
            return r;
        }

        int s = -1;

        for (addrinfo* a = list; a && s < 0; a = a->ai_next)
        {
            s = socket(a->ai_family, a->ai_socktype, a->ai_protocol);

            if (s >= 0)
            {
                timeval tv = { 10, 0 };

                setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
                setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

                if (connect(s, a->ai_addr, a->ai_addrlen) != 0)
                {
                    close(s);
                    s = -1;
                }
            }
        }

        freeaddrinfo(list);

        if (s < 0)
        {
            r.error = "Connection failed";
            return r;
        }

        std::string request = "GET " + path + " HTTP/1.0\r\nHost: " + hostPort + "\r\nUser-Agent: DimoboxBrowser/1.0\r\n"
            "Accept: text/html,text/plain,*/*\r\nConnection: close\r\n\r\n";

        send(s, request.data(), request.size(), 0);

        std::string response;
        char buffer[16384];
        ssize_t got;

        while ((got = recv(s, buffer, sizeof(buffer), 0)) > 0 && response.size() < MaxBody)
        {
            response.append(buffer, (size_t)got);
        }

        close(s);

        size_t end = response.find("\r\n\r\n");

        if (end == std::string::npos)
        {
            r.error = "Bad response";
            return r;
        }

        std::string head = response.substr(0, end);
        std::string lower = head;

        std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return (char)std::tolower(c); });

        r.status = std::atoi(head.c_str() + std::min<size_t>(9, head.size()));
        r.body = response.substr(end + 4);
        r.url = url;

        auto header = [&](const char* name) -> std::string
        {
            size_t at = lower.find(std::string("\r\n") + name + ":");

            if (at == std::string::npos)
            {
                return {};
            }

            at += std::strlen(name) + 3;

            size_t stop = head.find("\r\n", at);
            std::string v = head.substr(at, stop == std::string::npos ? std::string::npos : stop - at);

            while (!v.empty() && v[0] == ' ')
            {
                v.erase(0, 1);
            }

            return v;
        };

        r.contentType = header("content-type");

        if (r.status >= 300 && r.status < 400)
        {
            std::string location = header("location");

            if (!location.empty())
            {
                url = SafeUrl(location[0] == '/' ? "http://" + hostPort + location : location);
                continue;
            }
        }

        r.ok = true;
        return r;
    }

    r.error = "Too many redirects";
    return r;
#endif
}
