#include "PcGui.h"
#include "../third_party/json/json.hpp"
#include <algorithm>
#include <chrono>
#include <cctype>

void PcCoreGui::ScanInstalled(bool force)
{
    uint64_t now = (uint64_t)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    if (!force && installedScanMs && now - installedScanMs < 2000) return;
    installedScanMs = now;
    auto previous = std::move(installedApps);
    installedApps.clear();
    for (auto& drive : host.Drives())
    {
        if (!drive.volume || drive.letter < 'C' || drive.volume->ReadOnly()) continue;

        auto lower = [](std::string name)
        {
            for (char& c : name) c = (char)std::tolower((unsigned char)c);
            return name;
        };
        auto isLauncher = [&](const PcFileEntry& file)
        {
            return !file.directory && file.size > 0 && file.size <= 1024 * 1024 && lower(file.name).ends_with(".dapp");
        };
        auto add = [&](const std::string& folder, const std::string& path, const std::string& id,
            const std::string& version, const std::string& title, int64_t installedAt)
        {
            InstalledApp app{ drive.letter, path, title, folder, id, version, installedAt };
            if (app.title.empty()) app.title = DappInfo(drive.letter, path).title;
            installedApps.push_back(std::move(app));
        };
        auto scan = [&](const std::string& folder, const std::string& id)
        {
            std::vector<PcFileEntry> files;
            if (!drive.volume->List(folder, files)) return;
            const auto info = std::find_if(files.begin(), files.end(), [&](const auto& f)
            {
                return lower(f.name) == ".store.json" && !f.directory && f.size > 0 && f.size <= 16384;
            });
            if (info != files.end())
            {
                std::vector<uint8_t> record;
                if (!drive.volume->ReadFile(folder + "/.store.json", record) || record.size() > 16384) return;
                try
                {
                    const auto json = nlohmann::json::parse(record);
                    const auto entry = json.value("entry", "");
                    if (!PcAppSafePath(entry)) return;
                    const auto slash = entry.find_last_of('/');
                    const std::string parent = slash == std::string::npos ? folder : folder + "/" + entry.substr(0, slash);
                    const auto name = slash == std::string::npos ? entry : entry.substr(slash + 1);
                    std::vector<PcFileEntry> launchers;
                    if (parent == folder) launchers = files;
                    else if (!drive.volume->List(parent, launchers)) return;
                    const auto launcher = std::find_if(launchers.begin(), launchers.end(),
                        [&](const auto& f) { return lower(f.name) == lower(name) && isLauncher(f); });
                    if (launcher != launchers.end())
                    {
                        add(folder, folder + "/" + entry, json.value("id", id), json.value("version", ""),
                            json.value("title", ""), json.value("installed_at", int64_t{0}));
                    }
                }
                catch (...) {}
                return;
            }
            for (const auto& file : files)
            {
                if (isLauncher(file))
                    add(folder, folder.empty() ? file.name : folder + "/" + file.name, id, {}, {}, 0);
            }
        };
        scan("", "");
        std::vector<PcFileEntry> folders;
        if (drive.volume->List("APPS", folders))
        {
            for (const auto& folder : folders)
            {
                if (!folder.directory || !PcAppSafePath(folder.name)) continue;
                scan("APPS/" + folder.name, folder.name);
            }
        }
    }

    std::sort(installedApps.begin(), installedApps.end(), [](const auto& a, const auto& b)
    {
        if (a.installedAt != b.installedAt) return a.installedAt > b.installedAt;
        if (a.drive != b.drive) return a.drive < b.drive;
        return a.path < b.path;
    });
    // Позиции ярлыков привязываем к пути, если после установки поменялся порядок.
    if (!previous.empty())
    {
        int positions[20][2];
        for (int i = 0; i < 20; ++i)
        {
            positions[i][0] = iconPos[70 + i][0];
            positions[i][1] = iconPos[70 + i][1];
            iconPos[70 + i][0] = iconPos[70 + i][1] = -1;
        }
        for (size_t i = 0; i < std::min<size_t>(installedApps.size(), 20); ++i)
        {
            const auto& app = installedApps[i];
            for (size_t j = 0; j < std::min<size_t>(previous.size(), 20); ++j)
            {
                if (previous[j].drive == app.drive && previous[j].path == app.path)
                {
                    iconPos[70 + i][0] = positions[j][0];
                    iconPos[70 + i][1] = positions[j][1];
                    break;
                }
            }
        }
    }
}

std::string PcCoreGui::StoreInstalledVersion(const std::string& id, char* drive, std::string* entry)
{
    for (const auto& app : installedApps)
    {
        if (app.id != id && app.id.rfind(id + "-", 0) != 0) continue;
        if (drive) *drive = app.drive;
        if (entry) *entry = app.path;
        return app.version.empty() ? "локальная" : app.version;
    }
    return {};
}

bool PcCoreGui::StoreUninstall(const std::string&)
{
    // Удаление пользовательских файлов требует отдельного подтверждения; здесь оно не выполняется.
    return false;
}
