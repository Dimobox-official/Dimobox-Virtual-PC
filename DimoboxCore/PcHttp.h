#pragma once

#include <string>


// Загрузка страницы по HTTP/HTTPS для браузера оболочки Dimobox Core.
// Windows — WinHTTP (HTTPS, перенаправления, сжатие), остальные системы — сокеты, только http://.
struct PcHttpResult
{
    bool ok = false;
    int status = 0;
    std::string url;            // итоговый адрес (после перенаправлений)
    std::string contentType;
    std::string body;
    std::string error;
};

PcHttpResult PcHttpGet(const std::string& url);

// загрузка средствами хоста (Android: HttpURLConnection — HTTPS, перенаправления); false — не удалось
using PcHttpHook = bool (*)(const std::string& url, PcHttpResult& result);

void PcHttpSetHook(PcHttpHook hook);
