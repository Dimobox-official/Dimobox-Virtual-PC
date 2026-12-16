#include "PcAppCatalog.h"
#include "../third_party/json/json.hpp"
#include <algorithm>
#include <cctype>
#include <set>

uint64_t PcAppEntry::Size() const
{
    uint64_t total = 0;
    for (const auto& file : files) total += file.size;
    return total;
}

bool PcAppSafePath(const std::string& path)
{
    if (path.empty() || path.size() > 200 || path.front() == '/' || path.back() == '/') return false;
    std::string part;
    for (char c : path + '/')
    {
        if (c == '/')
        {
            if (part.empty() || part == "." || part == ".." || part.back() == '.' || part.back() == ' ') return false;
            part.clear();
        }
        else
        {
            if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-' || c == ' ')) return false;
            part += c;
        }
    }
    return true;
}

bool PcParseAppCatalog(const std::string& text, std::vector<PcAppEntry>& entries, std::string& error)
{
    entries.clear();
    if (text.size() > 1024 * 1024) { error = "Каталог слишком большой"; return false; }
    try
    {
        auto root = nlohmann::json::parse(text);
        if (root.value("schema", 0) != 1 || !root.contains("items") || !root["items"].is_array() || root["items"].size() > 256)
            throw std::runtime_error("Неподдерживаемый формат каталога");
        std::set<std::string> seen;
        std::vector<PcAppEntry> result;
        for (const auto& item : root["items"])
        {
            PcAppEntry app;
            app.id = item.at("id").get<std::string>();
            if (app.id.size() < 3 || app.id.size() > 40 || !std::all_of(app.id.begin(), app.id.end(), [](char c)
                { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-'; }) || !seen.insert(app.id).second)
                throw std::runtime_error("Неверный или повторяющийся ID приложения");
            app.version = item.at("version").get<std::string>();
            if (app.version.empty() || app.version.size() > 32 || !std::all_of(app.version.begin(), app.version.end(), [](char c)
                { return std::isalnum((unsigned char)c) || c == '.' || c == '-' || c == '_'; }))
                throw std::runtime_error("Неверная версия приложения");
            app.title = item.at("title").get<std::string>();
            app.description = item.value("description_ru", item.value("description", std::string()));
            app.license = item.at("license").get<std::string>();
            app.type = item.value("type", "app");
            app.entry = item.at("entry").get<std::string>();
            if (app.title.empty() || app.title.size() > 256 || app.description.size() > 2048 || app.license.empty() || app.license.size() > 256 ||
                !PcAppSafePath(app.entry) || (app.type != "app" && app.type != "iso"))
                throw std::runtime_error("Неверное описание приложения");
            const auto& files = item.at("files");
            if (!files.is_array() || files.empty() || files.size() > 64) throw std::runtime_error("Неверный список файлов");
            std::set<std::string> names;
            bool hasEntry = false;
            uint64_t total = 0;
            for (const auto& value : files)
            {
                PcAppFile file;
                file.name = value.at("name").get<std::string>();
                file.url = value.at("url").get<std::string>();
                file.sha256 = value.at("sha256").get<std::string>();
                if (!value.at("size").is_number_integer()) throw std::runtime_error("Неверный размер файла");
                file.size = value.at("size").get<uint64_t>();
                std::string lower = file.name;
                for (char& c : lower) c = (char)std::tolower((unsigned char)c);
                if (!PcAppSafePath(file.name) || !names.insert(lower).second || file.url.rfind("https://", 0) != 0 || file.url.size() > 2048 ||
                    std::any_of(file.url.begin(), file.url.end(), [](char c) { return (unsigned char)c <= 32 || c == '<' || c == '>'; }) ||
                    file.sha256.size() != 64 || !std::all_of(file.sha256.begin(), file.sha256.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); }) ||
                    file.size == 0 || file.size > (app.type == "app" ? 32ull : 512ull) * 1024 * 1024)
                    throw std::runtime_error("Неверный путь, ссылка, размер или SHA-256 файла");
                total += file.size;
                if (total > 512ull * 1024 * 1024) throw std::runtime_error("Пакет больше 512 МиБ");
                hasEntry = hasEntry || file.name == app.entry;
                app.files.push_back(std::move(file));
            }
            std::string extension = app.entry.size() >= 5 ? app.entry.substr(app.entry.size() - 5) : app.entry;
            for (char& c : extension) c = (char)std::tolower((unsigned char)c);
            bool validEntry = app.type == "app" ? extension == ".dapp" : app.entry.size() >= 4 && app.entry.substr(app.entry.size() - 4) == ".iso";
            if (!hasEntry || !validEntry || (app.type == "iso" && app.files.size() != 1)) throw std::runtime_error("Неверный файл запуска пакета");
            result.push_back(std::move(app));
        }
        entries = std::move(result);
        return true;
    }
    catch (const std::exception& exception)
    {
        error = std::string("Ошибка каталога: ") + exception.what();
        return false;
    }
}
