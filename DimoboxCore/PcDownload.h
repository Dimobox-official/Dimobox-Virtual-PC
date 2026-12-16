#pragma once
#include <cstdint>
#include <functional>
#include <string>

// Отдельная потоковая загрузка файлов: лимит браузерных страниц не увеличивается.
using PcDownloadProgress = std::function<bool(uint64_t, uint64_t)>;
using PcDownloadHook = bool (*)(const std::string&, const std::string&, uint64_t, const PcDownloadProgress&, std::string&);
void PcSetDownloadHook(PcDownloadHook hook);
bool PcDownloadFile(const std::string& url, const std::string& path, uint64_t limit,
    const PcDownloadProgress& progress, std::string& error);
std::string PcFileSha256(const std::string& path);
