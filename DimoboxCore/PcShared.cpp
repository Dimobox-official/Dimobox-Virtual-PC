#include "PcShared.h"
#include "PcDisk.h"
#include "PcVolume.h"
#include "DiskImage.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>
#include <system_error>
#include <unordered_map>
#include <vector>


namespace fs = std::filesystem;

namespace
{
    fs::path PathOf(const std::string& utf8)
    {
        return fs::path(std::u8string(reinterpret_cast<const char8_t*>(utf8.data()), utf8.size()));
    }

    std::string Utf8(const fs::path& p)
    {
        std::u8string s = p.u8string();

        return std::string(reinterpret_cast<const char*>(s.data()), s.size());
    }

    bool ReadHost(const fs::path& p, std::vector<uint8_t>& data)
    {
        std::ifstream in(p, std::ios::binary);

        if (!in)
        {
            return false;
        }

        data.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        return true;
    }

    // самые большие файлы не копируются (FAT32 — до 4 ГБ, а образ не должен расти без меры)
    const uint64_t MaxFile = 1ull << 31;

    // что лежит на диске общей папки (путь гостя -> размер, время, первый кластер) с последней сборки/синхронизации:
    // синхронизация читает только каталоги, а файлы — лишь изменённые (раньше каждые 3 с читались и сравнивались
    // ВСЕ файлы диска и папки — Windows 7 при открытии папки пишет на диск, и машина замирала на секунды)
    struct Meta
    {
        uint32_t size = 0, stamp = 0, cluster = 0;
        bool operator==(const Meta& o) const { return size == o.size && stamp == o.stamp && cluster == o.cluster; }
    };

    std::mutex gMetaLock;
    std::map<std::string, std::unordered_map<std::string, Meta>> gMeta;     // по папке компьютера

    void Remember(PcVolume& volume, const std::string& guest, std::unordered_map<std::string, Meta>& out)
    {
        std::vector<PcFileEntry> entries;

        if (!volume.List(guest.empty() ? "\\" : guest, entries))
        {
            return;
        }

        for (const PcFileEntry& e : entries)
        {
            if (e.name == "." || e.name == "..")
            {
                continue;
            }

            std::string path = guest + "\\" + e.name;

            if (e.directory) Remember(volume, path, out);
            else out[path] = { e.size, e.stamp, e.cluster };
        }
    }

    // список файлов папки компьютера (размер, время изменения, путь): совпал с прошлым — образ можно не собирать заново
    std::string HostList(const fs::path& host)
    {
        std::vector<std::string> lines;
        std::error_code ec;

        for (const fs::directory_entry& e : fs::recursive_directory_iterator(host, fs::directory_options::skip_permission_denied, ec))
        {
            if (e.is_regular_file(ec) && e.file_size(ec) <= MaxFile)
            {
                std::error_code ec2;
                auto t = fs::last_write_time(e.path(), ec2).time_since_epoch().count();
                lines.push_back(std::to_string(e.file_size(ec)) + "	" + std::to_string((long long)t) + "	" +
                    Utf8(fs::relative(e.path(), host, ec2)));
            }
        }

        std::sort(lines.begin(), lines.end());
        std::string text;
        for (const std::string& l : lines) text += l + "\n";
        return text;
    }

    std::string ReadText(const fs::path& p)
    {
        std::ifstream in(p, std::ios::binary);
        std::stringstream ss;
        ss << in.rdbuf();
        return ss.str();
    }

    void WriteText(const fs::path& p, const std::string& text)
    {
        std::ofstream out(p, std::ios::binary | std::ios::trunc);
        out << text;
    }

    long long gReadNs = 0, gWriteNs = 0;

    void CopyTree(PcVolume& volume, const fs::path& host, const std::string& guest, int& files, int& skipped)
    {
        std::error_code ec;

        for (const fs::directory_entry& e : fs::directory_iterator(host, ec))
        {
            std::string name = Utf8(e.path().filename());
            std::string target = guest + "\\" + name;

            if (e.is_directory(ec))
            {
                if (volume.MakeDirectory(target))
                {
                    CopyTree(volume, e.path(), target, files, skipped);
                }
                else
                {
                    skipped++;
                }
            }
            else if (e.is_regular_file(ec))
            {
                std::vector<uint8_t> data;
                auto r0 = std::chrono::steady_clock::now();
                bool readOk = e.file_size(ec) <= MaxFile && ReadHost(e.path(), data);
                auto r1 = std::chrono::steady_clock::now();
                bool writeOk = readOk && volume.WriteFile(target, data);
                gReadNs += (long long)std::chrono::duration_cast<std::chrono::nanoseconds>(r1 - r0).count();
                gWriteNs += (long long)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - r1).count();

                if (writeOk)
                {
                    files++;
                }
                else
                {
                    skipped++;
                }
            }
        }
    }

    void SyncTree(PcVolume& volume, const std::string& guest, const fs::path& host, int& written,
        std::unordered_map<std::string, Meta>* known)
    {
        std::vector<PcFileEntry> entries;

        if (!volume.List(guest.empty() ? "\\" : guest, entries))
        {
            return;
        }

        std::error_code ec;

        for (const PcFileEntry& e : entries)
        {
            if (e.name == "." || e.name == "..")
            {
                continue;
            }

            std::string source = guest + "\\" + e.name;
            fs::path target = host / PathOf(e.name);

            if (e.directory)
            {
                fs::create_directories(target, ec);
                SyncTree(volume, source, target, written, known);
                continue;
            }

            // не изменился с прошлого раза (размер, время, кластер те же) — не читать
            Meta meta{ e.size, e.stamp, e.cluster };

            if (known)
            {
                auto it = known->find(source);

                if (it != known->end() && it->second == meta)
                {
                    continue;
                }

                (*known)[source] = meta;
            }

            std::vector<uint8_t> data;

            if (!volume.ReadFile(source, data))
            {
                continue;
            }

            std::vector<uint8_t> old;

            if (fs::exists(target, ec) && fs::file_size(target, ec) == data.size() && ReadHost(target, old) && old == data)
            {
                continue;
            }

            std::ofstream out(target, std::ios::binary | std::ios::trunc);

            if (out.write((const char*)data.data(), (std::streamsize)data.size()))
            {
                written++;
            }
        }
    }
}



bool BuildSharedDisk(const std::string& hostDir, const std::string& imagePath, std::string& message)
{
    std::error_code ec;
    fs::path host = PathOf(hostDir);

    if (!fs::is_directory(host, ec))
    {
        message = "Shared folder not found: " + hostDir;
        return false;
    }

    // размер: содержимое + запас 512 МБ, не меньше 600 МБ (тогда FAT32) и не больше 32 ГБ
    uint64_t total = 0;

    for (const fs::directory_entry& e : fs::recursive_directory_iterator(host, fs::directory_options::skip_permission_denied, ec))
    {
        if (e.is_regular_file(ec) && e.file_size(ec) <= MaxFile)
        {
            total += e.file_size(ec) + 4096;
        }
    }

    uint64_t sizeMb = std::clamp<uint64_t>(total / (1024 * 1024) * 11 / 10 + 512, 600, 32768);

    // папка не менялась с прошлой сборки (или синхронизации) — тот же образ, без копирования
    fs::path listPath = PathOf(imagePath + ".host");
    std::string list = HostList(host);

    if (fs::exists(PathOf(imagePath), ec) && fs::exists(listPath, ec) && ReadText(listPath) == list)
    {
        PcDisk disk;

        if (disk.Open(imagePath, false))
        {
            std::vector<std::unique_ptr<PcVolume>> volumes = OpenDiskVolumes(disk);

            if (!volumes.empty())
            {
                std::unordered_map<std::string, Meta> known;
                Remember(*volumes[0], "", known);

                std::lock_guard<std::mutex> lock(gMetaLock);
                gMeta[hostDir] = std::move(known);
                message = "Shared folder " + hostDir + ": unchanged, image reused";
                return true;
            }
        }
    }

    fs::remove(listPath, ec);
    fs::remove(PathOf(imagePath), ec);

    if (!CreateRawDisk(imagePath, (uint32_t)sizeMb))
    {
        message = "Cannot create " + imagePath;
        return false;
    }

    PcDisk disk;

    if (!disk.Open(imagePath, false))
    {
        message = "Cannot open " + imagePath;
        return false;
    }

    std::string description;

    if (!PartitionDisk(disk, "mbr", "fat32", description))
    {
        message = "Cannot format the shared disk";
        return false;
    }

    std::vector<std::unique_ptr<PcVolume>> volumes = OpenDiskVolumes(disk);

    if (volumes.empty())
    {
        message = "Shared disk has no volume";
        return false;
    }

    int files = 0;
    int skipped = 0;

    // отладка: DIMOBOX_SHAREDLOG=1 — время этапов сборки
    static const bool log = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_SHAREDLOG"); bool r = v != nullptr; free(v); return r; }();
    auto t0 = std::chrono::steady_clock::now();
    auto ms = [&]() { return (long long)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count(); };
    if (log) std::printf("shared: format done\n");

    volumes[0]->Batch(true);
    CopyTree(*volumes[0], host, "", files, skipped);
    volumes[0]->Batch(false);
    if (log) std::printf("shared: copy %lld ms (read %lld, write %lld)\n", ms(), gReadNs / 1000000, gWriteNs / 1000000);

    disk.Flush();

    {
        std::unordered_map<std::string, Meta> known;
        Remember(*volumes[0], "", known);

        std::lock_guard<std::mutex> lock(gMetaLock);
        gMeta[hostDir] = std::move(known);
    }

    WriteText(listPath, list);
    if (log) std::printf("shared: total after copy %lld ms\n", ms());

    message = "Shared folder " + hostDir + ": " + std::to_string(files) + " files" +
        (skipped ? ", " + std::to_string(skipped) + " skipped" : "");

    return true;
}


bool SyncSharedDisk(const std::string& imagePath, const std::string& hostDir, std::string& message)
{
    PcDisk disk;

    if (!disk.Open(imagePath, false))
    {
        message = "Cannot open " + imagePath;
        return false;
    }

    return SyncSharedDisk(disk, hostDir, message);
}


bool SyncSharedDisk(PcDisk& disk, const std::string& hostDir, std::string& message)
{
    // чтение диска не должно считаться записью машины
    uint32_t writes = disk.writes;

    std::vector<std::unique_ptr<PcVolume>> volumes = OpenDiskVolumes(disk);

    if (volumes.empty())
    {
        message = "Shared disk has no volume";
        return false;
    }

    int written = 0;

    {
        std::lock_guard<std::mutex> lock(gMetaLock);
        auto it = gMeta.find(hostDir);
        SyncTree(*volumes[0], "", PathOf(hostDir), written, it != gMeta.end() ? &it->second : nullptr);
    }

    disk.writes = writes;

    // папка изменилась нами же (файлы гостя) — список для повторного использования образа
    if (written > 0 && !disk.path.empty())
    {
        WriteText(PathOf(disk.path + ".host"), HostList(PathOf(hostDir)));
    }

    message = "Shared folder: " + std::to_string(written) + " files copied back";

    return true;
}
