#include "PcGui.h"
#include "PcGuiText.h"
#include "PcDownload.h"
#include "PcHttp.h"
#include "PcDisk.h"
#include "PcCoreImport.h"
#include "../third_party/json/json.hpp"
#include <chrono>
#include <set>
#include "PcCoreAppsData.inc"
#include <atomic>
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <thread>

namespace
{
    const char* CatalogUrl = "https://raw.githubusercontent.com/Dimobox-official/Dimobox-Core-App-Store/main/catalog.json";
    std::filesystem::path UPath(const std::string& s)
    {
        return std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(s.data()), s.size()));
    }
    std::string UtfPath(const std::filesystem::path& path)
    {
        auto s = path.u8string();
        return std::string(reinterpret_cast<const char*>(s.data()), s.size());
    }
}

struct PcCoreGui::StoreJob
{
    std::atomic<bool> cancel{false}, done{false};
    std::atomic<uint64_t> bytes{0};
    uint64_t total = 0;
    bool catalog = false, success = false;
    PcAppEntry app;
    std::vector<PcAppEntry> entries;
    std::filesystem::path folder;
    std::string error;
    size_t installed = 0;
    char drive = 0;
    std::vector<std::vector<uint8_t>> payload;
};

void PcCoreGui::StopStore()
{
    if (storeJob) storeJob->cancel = true;
}

void PcCoreGui::StoreWheel(int steps)
{
    const int maxTop = std::max(0, (int)storeVisibleRows.size() - storePageRows);
    storeTop = (int)std::clamp<int64_t>((int64_t)storeTop + steps, 0, maxTop);
    dirty = true;
}


void PcCoreGui::StoreCommand(int command)
{
    dirty = true;
    if (command == 54)
    {
        ScanInstalled(true);
        if (storeSelected < 0 || storeSelected >= (int)storeEntries.size()) return;
        std::string entry;
        storeImportDrive = 0;
        StoreInstalledVersion(storeEntries[storeSelected].id, &storeImportDrive, &entry);
        storeImportFolder = entry.substr(0, entry.find_last_of("/\\"));
        if (!storeImportDrive || !PcCoreRequestImport()) storeMessage = "Выбор файла доступен в Android; на ПК скопируйте WAD/PAK в папку игры";
        else storeMessage = "Выберите WAD или PAK в памяти телефона";
        return;
    }
    if (command == 52 || command == 53) { storeTab = command == 52; storeTop = storeSelected = 0; return; }
    if (command == 50 || command == 51)
    {
        ScanInstalled(true);
        if (storeSelected < 0 || storeSelected >= (int)storeEntries.size()) return;
        char drive = 0; std::string entry;
        StoreInstalledVersion(storeEntries[storeSelected].id, &drive, &entry);
        if (!drive) { storeMessage = "Сначала установите приложение"; return; }
        if (command == 50) OpenExternal(drive, entry);
        else
        {
            auto slash = entry.find_last_of("/\\");
            panes[active].drive = drive;
            panes[active].path = slash == std::string::npos ? "\\" : entry.substr(0, slash);
            Load(active); FocusFiles();
        }
        return;
    }
    if (command == 6)
    {
        OpenApp(App::Browser);
        BrowserGo("https://github.com/Dimobox-official/Dimobox-Core-App-Store/issues/new/choose");
        return;
    }
    if (command == 5)
    {
        if (noteModified) { storeMessage = "Сначала сохраните документ в Блокноте"; dirty = true; return; }
        for (const auto& drive : host.Drives())
        {
            auto volume = drive.volume;
            if (drive.letter < 'C' || drive.letter == 'X' || !volume || volume->ReadOnly() || volume->Describe().find("FAT") == std::string::npos) continue;
            if (!volume->IsDirectory("APPS") && !volume->MakeDirectory("APPS")) continue;
            std::string id;
            for (int i = 1; i < 1000; i++)
            {
                id = "my-app-" + std::to_string(i);
                if (!volume->IsDirectory("APPS/" + id)) break;
                id.clear();
            }
            if (id.empty() || !volume->MakeDirectory("APPS/" + id)) continue;
            std::string path = "APPS/" + id + "/main.dapp";
            const std::string source =
                "-- Edit, save, then press Run. Files stay inside this app folder.\r\n"
                "dimo.title('My application')\r\n"
                "local count = 0\r\n"
                "function draw(w, h, t)\r\n"
                "    dimo.clear(0x182333)\r\n"
                "    dimo.text(20, 20, 'Hello from Dimobox Core!', 0xffffff)\r\n"
                "    dimo.text(20, 50, 'Keys: '..count, 0x90d8ff)\r\n"
                "end\r\n"
                "function key(ascii, scan)\r\n"
                "    count = count + 1\r\n"
                "end\r\n";
            if (!volume->WriteFile(path, std::vector<uint8_t>(source.begin(), source.end()))) continue;
            std::string manifest = "{\"id\":\"" + id + "\",\"title\":\"My application\",\"version\":\"1.0.0\",\"description_ru\":\"My first app\",\"license\":\"MIT\",\"type\":\"app\",\"entry\":\"main.dapp\",\"files\":[\"main.dapp\"]}\n";
            volume->WriteFile("APPS/" + id + "/manifest.json", std::vector<uint8_t>(manifest.begin(), manifest.end()));
            Load(0); Load(1);
            OpenApp(App::Notepad);
            NoteOpen(drive.letter, path);
            storeMessage = "Создано: " + std::string(1, drive.letter) + ":/" + path;
            dirty = true;
            return;
        }
        storeMessage = "Не удалось создать проект: нужен свободный диск FAT";
        dirty = true;
        return;
    }
    if (command == 2) { StopStore(); return; }
    if (command == 3 || command == 4) { StoreWheel(command == 3 ? -1 : 1); return; }
    if (command >= 10 && command < 30)
    {
        int row = storeTop + command - 10;
        if (row >= 0 && row < (int)storeVisibleRows.size()) storeSelected = storeVisibleRows[row];
        dirty = true;
        return;
    }
    if (storeJob) return;
    auto job = std::make_shared<StoreJob>();
    if (command == 0)
    {
        job->catalog = true;
        storeMessage = "Загрузка каталога...";
        storeJob = job;
        std::thread([job]
        {
            auto result = PcHttpGet(CatalogUrl);
            if (!result.ok) job->error = "Не удалось загрузить каталог: " + result.error;
            else job->success = PcParseAppCatalog(result.body, job->entries, job->error);
            job->done = true;
        }).detach();
    }
    else if (command == 1 && storeSelected < (int)storeEntries.size())
    {
        std::string settings = host.SettingsFile();
        if (settings.empty()) { storeMessage = "У ВМ нет папки для загрузок"; return; }
        job->app = storeEntries[storeSelected];
        if (job->app.type == "app" || job->app.type == "iso")
        {
            for (const auto& drive : host.Drives())
            {
                if (drive.letter >= 'C' && drive.letter != 'X' && drive.volume && !drive.volume->ReadOnly() &&
                    drive.volume->Describe().find("FAT") != std::string::npos)
                { job->drive = drive.letter; break; }
            }
            if (!job->drive) { storeMessage = "Нужен доступный для записи диск FAT"; return; }
            auto volume = VolumeOf(job->drive);
            if (volume && volume->IsDirectory("APPS/" + job->app.id + "-" + job->app.version))
            { storeMessage = "Эта версия уже установлена в APPS; её данные сохранены"; return; }
        }
        job->total = job->app.Size();
        job->folder = UPath(settings).parent_path() / "app-downloads" / (job->app.id + "-" + job->app.version);
        storeMessage = "Скачивание и проверка...";
        storeJob = job;
        auto builtin = std::find_if(std::begin(CoreAppsItems), std::end(CoreAppsItems), [&](const auto& a) { return job->app.id == a.id; });
        if (builtin != std::end(CoreAppsItems))
        {
            for (int i = 0; i < builtin->count; i++)
            {
                auto& file = CoreAppsFiles[builtin->first + i];
                std::vector<uint8_t> data(file.size);
                for (uint32_t n = 0; n < file.size; n++) data[n] = CoreAppsBlob[file.offset + n] ^ CoreAppsKey[(file.offset + n) % (sizeof(CoreAppsKey) - 1)];
                job->payload.push_back(std::move(data));
            }
            job->success = true; job->done = true;
            return;
        }
        std::thread([job]
        {
            try
            {
                std::filesystem::create_directories(job->folder);
                uint64_t base = 0;
                for (size_t i = 0; i < job->app.files.size(); i++)
                {
                    const auto& file = job->app.files[i];
                    auto temp = job->folder / (std::to_string(i) + ".part");
                    auto progress = [job, base](uint64_t n, uint64_t) { job->bytes = base + n; return !job->cancel; };
                    auto cached = job->folder / file.name;
                    bool ok = false;
                    if (!job->cancel && job->app.type == "iso" && std::filesystem::exists(cached) &&
                        std::filesystem::file_size(cached) == file.size && PcFileSha256(UtfPath(cached)) == file.sha256)
                    { std::filesystem::copy_file(cached, temp, std::filesystem::copy_options::overwrite_existing); ok = true; }
                    else ok = !job->cancel && PcDownloadFile(file.url, UtfPath(temp), file.size, progress, job->error);
                    if (ok) ok = std::filesystem::file_size(temp) == file.size && PcFileSha256(UtfPath(temp)) == file.sha256;
                    if (!ok)
                    {
                        std::filesystem::remove(temp);
                        if (job->error.empty()) job->error = "Размер или SHA-256 файла не совпадает";
                        job->done = true;
                        return;
                    }
                    base += file.size;
                }
                job->success = true;
            }
            catch (const std::exception&) { job->error = "Ошибка записи файлов загрузки"; }
            job->done = true;
        }).detach();
    }
    dirty = true;
}

void PcCoreGui::StoreTick()
{
    PcCoreImportResult imported;
    if (storeImportDrive && PcCoreTakeImport(imported))
    {
        dirty = true;
        storeMessage = imported.error;
        if (imported.error.empty() && !imported.path.empty())
        {
            std::string lower = imported.name;
            for (char& c : lower) c = (char)std::tolower((unsigned char)c);
            std::string name;
            if (lower.size() >= 4 && lower.substr(lower.size()-4) == ".wad") name = "doom.wad";
            if (lower == "pak0.pak" || lower == "pak1.pak") name = "id1/" + lower;
            auto volume = VolumeOf(storeImportDrive);
            try
            {
                if (name.empty() || !volume || volume->ReadOnly()) throw std::runtime_error("Выберите doom.wad, pak0.pak или pak1.pak");
                auto size = std::filesystem::file_size(UPath(imported.path));
                if (!size || size > 32 * 1024 * 1024) throw std::runtime_error("Файл больше 32 МиБ или пуст");
                std::ifstream input(UPath(imported.path),std::ios::binary);
                std::vector<uint8_t> data((std::istreambuf_iterator<char>(input)),{});
                if (data.size()!=size || data.size()<4) throw std::runtime_error("Не удалось прочитать файл");
                bool wad=name=="doom.wad";
                std::string magic(data.begin(),data.begin()+4);
                if (wad ? (magic!="IWAD" && magic!="PWAD") : magic!="PACK") throw std::runtime_error("Неверный формат игровых данных");
                if (!wad && !volume->IsDirectory(storeImportFolder+"/id1")) volume->MakeDirectory(storeImportFolder+"/id1");
                if (!volume->WriteFile(storeImportFolder+"/"+name,data)) throw std::runtime_error("Не удалось сохранить файл на диск ВМ");
                Load(0); Load(1); storeMessage="Игровые данные добавлены. Нажмите «Запустить»";
            }
            catch(const std::exception& e) { storeMessage=e.what(); }
            std::error_code error; std::filesystem::remove(UPath(imported.path),error);
        }
        storeImportDrive=0;
    }
    if (!storeJob) return;
    auto job = storeJob;
    dirty = true;
    if (!job->done) return;
    if (job->cancel || !job->success)
    {
        storeMessage = job->cancel ? "Загрузка отменена" : job->error;
        storeJob.reset();
        return;
    }
    if (job->catalog)
    {
        for (auto& entry : job->entries)
        {
            auto old = std::find_if(storeEntries.begin(), storeEntries.end(), [&](const auto& a) { return a.id == entry.id; });
            if (old == storeEntries.end()) storeEntries.push_back(std::move(entry));
            else *old = std::move(entry);
        }
        storeSelected = storeTop = 0;
        storeMessage = storeEntries.empty() ? "Каталог пока пуст" : "Каталог обновлён";
        storeJob.reset();
        return;
    }
    try
    {
        if (job->app.type == "iso")
        {
            auto target = job->folder / job->app.entry;
            // Проверенный ISO сохраняется отдельно от эмулятора и диска ВМ.
            std::filesystem::create_directories(target.parent_path());
            std::filesystem::copy_file(job->folder / "0.part", target, std::filesystem::copy_options::overwrite_existing);
            std::filesystem::remove(job->folder / "0.part");
            PcCdrom cd;
            if (!cd.Open(UtfPath(target))) throw std::runtime_error("Не удалось открыть скачанный ISO");
            auto iso = OpenIsoVolume(cd);
            if (!iso) throw std::runtime_error("ISO не содержит доступной файловой системы");
            std::vector<PcAppFile> files;
            uint64_t total = 0;
            std::string launcher;
            std::function<void(std::string, int)> walk = [&](std::string folder, int depth)
            {
                if (depth > 8) throw std::runtime_error("Слишком много вложенных папок ISO");
                std::vector<PcFileEntry> list;
                if (!iso->List(folder, list)) throw std::runtime_error("Не удалось прочитать ISO");
                for (auto& item : list)
                {
                    if (item.name == "." || item.name == "..") continue;
                    std::string name = folder.empty() ? item.name : folder + "/" + item.name;
                    if (!PcAppSafePath(name)) throw std::runtime_error("Недопустимое имя внутри ISO");
                    if (item.directory) { walk(name, depth + 1); continue; }
                    if (files.size() >= 64 || item.size > 32 * 1024 * 1024 || (total += item.size) > 512ull * 1024 * 1024)
                        throw std::runtime_error("Превышен размер устанавливаемого приложения");
                    PcAppFile f; f.name = name; f.size = item.size;
                    std::vector<uint8_t> bytes;
                    if (!iso->ReadFile(name, bytes) || bytes.size() != item.size) throw std::runtime_error("Ошибка чтения файлов ISO");
                    std::string lower = name;
                    for (char& c : lower) c = (char)std::tolower((unsigned char)c);
                    if (lower.size() > 5 && lower.substr(lower.size() - 5) == ".dapp") launcher = name;
                    files.push_back(std::move(f)); job->payload.push_back(std::move(bytes));
                }
            };
            walk("", 0);
            if (launcher.empty()) throw std::runtime_error("В ISO нет приложения .dapp");
            job->app.files = std::move(files); job->app.entry = launcher; job->app.type = "app";
        }
        PcVolume* volume = VolumeOf(job->drive);
        if (!volume || volume->ReadOnly()) throw std::runtime_error("Диск отключён или защищён от записи");
        std::string folder = "APPS/" + job->app.id + "-" + job->app.version;
        auto mkdirs = [&](const std::string& name)
        {
            size_t slash = 0;
            while ((slash = name.find('/', slash)) != std::string::npos)
            {
                auto dir = name.substr(0, slash++);
                if (!volume->IsDirectory(dir) && !volume->MakeDirectory(dir)) throw std::runtime_error("Не удалось создать папку приложения");
            }
        };
        // Файл запуска записывается последним: незавершённый пакет нельзя случайно запустить.
        std::vector<size_t> order;
        for (size_t i = 0; i < job->app.files.size(); i++) if (job->app.files[i].name != job->app.entry) order.push_back(i);
        for (size_t i = 0; i < job->app.files.size(); i++) if (job->app.files[i].name == job->app.entry) order.push_back(i);
        size_t i = order.at(job->installed);
        const auto& file = job->app.files[i];
        std::string name = folder + "/" + file.name;
        mkdirs(name);
        std::vector<uint8_t> data;
        if (!job->payload.empty()) data = job->payload.at(i);
        else
        {
            std::ifstream input(job->folder / (std::to_string(i) + ".part"), std::ios::binary);
            data.assign(std::istreambuf_iterator<char>(input), {});
        }
        if (data.size() != file.size || !volume->WriteFile(name, data)) throw std::runtime_error("Не удалось записать приложение; проверьте свободное место");
        job->installed++;
        storeMessage = "Установка: " + std::to_string(job->installed) + "/" + std::to_string(order.size());
        if (job->installed == order.size())
        {
            const auto installedAt = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count();
            nlohmann::json record = {{"id", job->app.id}, {"version", job->app.version},
                {"title", job->app.title}, {"entry", job->app.entry}, {"installed_at", installedAt}};
            auto recordText = record.dump();
            if (!volume->WriteFile(folder + "/.store.json", std::vector<uint8_t>(recordText.begin(), recordText.end())))
            {
                throw std::runtime_error("Не удалось зарегистрировать приложение. Проверьте свободное место.");
            }
            Load(0);
            Load(1);
            dappIcons.clear();
            ScanInstalled(true);
            startAppOffset = 0;
            desktopSelected = -1;
            const auto selected = std::find_if(storeEntries.begin(), storeEntries.end(),
                [&](const auto& app) { return app.id == job->app.id; });
            if (selected != storeEntries.end())
            {
                storeSelected = (int)(selected - storeEntries.begin());
            }
            storeMessage = "Установлено. Значок на рабочем столе и в «Пуске».";
            if (!job->folder.empty()) for (size_t n = 0; n < order.size(); n++) std::filesystem::remove(job->folder / (std::to_string(n) + ".part"));
            storeJob.reset();
        }
    }
    catch (const std::exception& error)
    {
        storeMessage = error.what();
        storeJob.reset();
    }
}

void PcCoreGui::DrawStore(int x, int y, int w, int h)
{
    PcGuiText::Utf8Scope utf8;
    if (!storeAutoLoaded)
    {
        storeAutoLoaded = true;
        for (const auto& item : CoreAppsItems)
        {
            PcAppEntry app; app.id = item.id; app.title = item.title; app.description = item.description;
            app.version = "1.0"; app.license = "Dimobox"; app.type = "app"; app.entry = item.entry;
            for (int i = 0; i < item.count; i++)
            {
                const auto& f = CoreAppsFiles[item.first + i];
                PcAppFile file; file.name = f.name; file.size = f.size; app.files.push_back(file);
            }
            storeEntries.push_back(std::move(app));
        }
        StoreCommand(0);
    }
    Fill(x,y,w,h,0xF3F6FB);
    DrawIcon((int)IconKind::Store,x+12,y+10,38,0x25A36F);
    TextStyle(x+60,y+9,"Приложения Core",0x1B2D48,1);
    Text(x+60,y+30,"Установка и запуск прямо в вашей системе",0x65758B);
    auto button = [&](int bx,int by,int bw,const std::string& title,int cmd,bool pressed=false)
    {
        DrawButton(bx,by,bw,26,title,pressed);
        appButtons.push_back({bx,by,bw,26,4600+cmd,title});
    };
    button(x+12,y+57,100,"Каталог",53,storeTab==0);
    button(x+118,y+57,145,"Установленные",52,storeTab==1);
    button(x+w-116,y+12,104,"Обновить",0);
    button(x+272,y+57,90,"Создать",5);
    if (w>550) button(x+370,y+57,140,"Опубликовать",6);
    ScanInstalled();
    std::vector<int> shown;
    for (size_t i=0;i<storeEntries.size();i++)
        if (!storeTab || !StoreInstalledVersion(storeEntries[i].id).empty()) shown.push_back((int)i);
    const int rows = storePageRows = std::clamp((h - 244) / 60, 1, 20);
    storeTop=std::clamp(storeTop,0,std::max(0,(int)shown.size()-rows));
    button(x+w-76,y+57,28,"^",3); button(x+w-42,y+57,28,"v",4);
    for (int row=0;row<rows && storeTop+row<(int)shown.size();row++)
    {
        int index=shown[storeTop+row],cy=y+94+row*60;
        const auto& app=storeEntries[index];
        bool selected=index==storeSelected;
        Fill(x+12,cy,w-24,55,selected?0xDDEBFE:0xFFFFFF);
        int kind=(int)IconKind::Code; uint32_t color=0x5273C2;
        IconByName(app.id,kind,color); DrawIcon(kind,x+20,cy+7,40,color);
        TextStyle(x+72,cy+8,app.title,0x1C304C,1);
        std::string state=StoreInstalledVersion(app.id);
        Text(x+72,cy+29,state.empty() ? app.version+" · "+std::to_string(app.Size()/1024)+" КиБ" : "Установлено · "+state,0x65758B);
        appButtons.push_back({x+12,cy,w-24,55,4610+row,app.title});
    }
    // Команды строк используют индексы каталога, даже после фильтра «Установленные».
    storeVisibleRows=std::move(shown);
    if (storeSelected>=0 && storeSelected<(int)storeEntries.size())
    {
        const auto& app=storeEntries[storeSelected];
        Fill(x+12,y+h-142,w-24,80,0xFFFFFF);
        Text(x+22,y+h-134,app.title,0x1C304C);
        Text(x+22,y+h-112,app.description,0x65758B);
        std::string installed=StoreInstalledVersion(app.id);
        button(x+22,y+h-85,115,installed.empty()?"Установить":"Запустить",installed.empty()?1:50);
        if (!installed.empty()) button(x+145,y+h-85,110,"Файлы",51);
        if (!installed.empty() && (app.id=="doom-port" || app.id=="quake-port")) button(x+263,y+h-85,170,"Добавить WAD/PAK",54);
        if (storeJob) button(x+w-130,y+h-85,108,"Отмена",2);
    }
    Text(x+14,y+h-47,storeMessage.empty()?"Выберите приложение для установки":storeMessage,0x34506B);
    if (storeJob && storeJob->total)
    {
        Fill(x+14,y+h-20,w-28,7,0xD8E1EE);
        Fill(x+14,y+h-20,(int)((w-28)*std::min(storeJob->bytes.load(),storeJob->total)/storeJob->total),7,0x25A36F);
    }
}
