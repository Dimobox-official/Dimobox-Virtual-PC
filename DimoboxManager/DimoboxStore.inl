// Магазин ОС: каталог готовых машин (Windows, Linux, DOS) из GitHub Releases или от сообщества.
//
//   Каталог — catalog.json (формат общий с Android, описан в docs/store/README_RU.md):
//     { "name": "...", "sources": ["адрес другого каталога", ...],
//       "items": [ { "id", "title", "os", "author", "description", "description_ru",
//                    "size", "unpacked", "sha256", "parts": ["адрес куска 1", ...] } ] }
//   Машина — zip с папкой ВМ (vm.cfg и диски); большие архивы режутся на куски до 2 ГБ (лимит GitHub),
//   куски скачиваются подряд в один файл. Распаковка — tar.exe из Windows 10 (умеет zip и zip64).
//   Подключается внутрь безымянного пространства имён DimoboxManager.cpp.

// заголовки (winhttp, bcrypt, thread, mutex, functional) подключены в начале DimoboxManager.cpp

#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "bcrypt.lib")

const wchar_t* StoreClass = L"DimoboxManagerStore";

// основной каталог; заменить можно переменной DIMOBOX_STORE_URL или значением StoreUrl в HKCU\Software\Dimobox
const wchar_t* StoreDefaultUrl = L"https://raw.githubusercontent.com/Dimobox-official/Dimobox-VM-Store/main/catalog.json";

enum
{
    IdStoreList = 600, IdStoreGet, IdStoreReload, IdStoreClose,
    WmStoreCatalog = WM_APP + 40, WmStoreProgress, WmStoreDone
};

struct StoreItem
{
    std::string id, title, os, author, description, descriptionRu, sha256, source;
    uint64_t size = 0, unpacked = 0;
    std::vector<std::string> parts;
};

// общее состояние окна и фоновой работы: живёт, пока нужно хотя бы одному из них
struct StoreShared
{
    std::atomic<bool> cancel{ false };
    std::atomic<HWND> hwnd{ nullptr };
    std::mutex lock;
    std::vector<StoreItem> items;
    std::wstring error;
    uint64_t done = 0, total = 0;
    std::wstring phase;
    std::wstring result;
    bool ok = false;
};

struct StoreState
{
    std::shared_ptr<StoreShared> shared = std::make_shared<StoreShared>();
    HWND list = nullptr, info = nullptr, progress = nullptr, status = nullptr, get = nullptr, reload = nullptr;
    bool busy = false;
    bool created = false;
};


// ------------------------------------------------------------
// Разбор JSON: только то, что нужно каталогу (объекты, массивы, строки, числа, true/false/null)
// ------------------------------------------------------------

struct JsonValue
{
    enum Kind { Null, Bool, Number, String, Array, Object } kind = Null;
    double number = 0;
    std::string text;
    std::vector<JsonValue> items;
    std::vector<std::pair<std::string, JsonValue>> fields;

    const JsonValue* Get(const char* key) const
    {
        for (const auto& f : fields)
        {
            if (f.first == key) return &f.second;
        }

        return nullptr;
    }

    std::string Str(const char* key) const
    {
        const JsonValue* v = Get(key);
        return v && v->kind == String ? v->text : std::string();
    }

    uint64_t Num(const char* key) const
    {
        const JsonValue* v = Get(key);
        if (!v) return 0;
        if (v->kind == Number) return v->number > 0 ? (uint64_t)v->number : 0;
        if (v->kind == String) return _strtoui64(v->text.c_str(), nullptr, 10);
        return 0;
    }
};

struct JsonReader
{
    const char* p;
    const char* end;
    int depth = 0;

    void Space()
    {
        while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) p++;
    }

    static void PutUtf8(std::string& s, unsigned c)
    {
        if (c < 0x80) s += (char)c;
        else if (c < 0x800) { s += (char)(0xC0 | (c >> 6)); s += (char)(0x80 | (c & 63)); }
        else if (c < 0x10000) { s += (char)(0xE0 | (c >> 12)); s += (char)(0x80 | ((c >> 6) & 63)); s += (char)(0x80 | (c & 63)); }
        else { s += (char)(0xF0 | (c >> 18)); s += (char)(0x80 | ((c >> 12) & 63)); s += (char)(0x80 | ((c >> 6) & 63)); s += (char)(0x80 | (c & 63)); }
    }

    bool Hex4(unsigned& c)
    {
        if (end - p < 4) return false;
        c = 0;

        for (int i = 0; i < 4; i++)
        {
            char h = *p++;
            c <<= 4;
            if (h >= '0' && h <= '9') c |= h - '0';
            else if (h >= 'a' && h <= 'f') c |= h - 'a' + 10;
            else if (h >= 'A' && h <= 'F') c |= h - 'A' + 10;
            else return false;
        }

        return true;
    }

    bool ReadString(std::string& out)
    {
        if (p >= end || *p != '"') return false;
        p++;

        while (p < end && *p != '"')
        {
            char c = *p++;

            if (c != '\\')
            {
                out += c;
                continue;
            }

            if (p >= end) return false;
            c = *p++;

            switch (c)
            {
            case 'n': out += '\n'; break;
            case 't': out += '\t'; break;
            case 'r': out += '\r'; break;
            case 'b': out += '\b'; break;
            case 'f': out += '\f'; break;
            case 'u':
            {
                unsigned u;
                if (!Hex4(u)) return false;

                // суррогатная пара
                if (u >= 0xD800 && u < 0xDC00 && end - p >= 6 && p[0] == '\\' && p[1] == 'u')
                {
                    p += 2;
                    unsigned low;
                    if (!Hex4(low)) return false;
                    u = 0x10000 + ((u - 0xD800) << 10) + (low - 0xDC00);
                }

                PutUtf8(out, u);
                break;
            }
            default: out += c; break;
            }
        }

        if (p >= end) return false;
        p++;
        return true;
    }

    bool Read(JsonValue& v)
    {
        if (++depth > 32) return false;
        Space();
        if (p >= end) return false;

        bool ok = true;

        if (*p == '{')
        {
            v.kind = JsonValue::Object;
            p++;
            Space();

            if (p < end && *p == '}') p++;
            else
            {
                while (ok)
                {
                    Space();
                    std::string key;
                    JsonValue value;
                    ok = ReadString(key);
                    Space();
                    ok = ok && p < end && *p++ == ':';
                    ok = ok && Read(value);
                    if (!ok) break;
                    v.fields.emplace_back(std::move(key), std::move(value));
                    Space();
                    if (p < end && *p == ',') { p++; continue; }
                    ok = p < end && *p++ == '}';
                    break;
                }
            }
        }
        else if (*p == '[')
        {
            v.kind = JsonValue::Array;
            p++;
            Space();

            if (p < end && *p == ']') p++;
            else
            {
                while (ok)
                {
                    JsonValue value;
                    ok = Read(value);
                    if (!ok) break;
                    v.items.push_back(std::move(value));
                    Space();
                    if (p < end && *p == ',') { p++; continue; }
                    ok = p < end && *p++ == ']';
                    break;
                }
            }
        }
        else if (*p == '"')
        {
            v.kind = JsonValue::String;
            ok = ReadString(v.text);
        }
        else if (end - p >= 4 && !strncmp(p, "true", 4)) { v.kind = JsonValue::Bool; v.number = 1; p += 4; }
        else if (end - p >= 5 && !strncmp(p, "false", 5)) { v.kind = JsonValue::Bool; p += 5; }
        else if (end - p >= 4 && !strncmp(p, "null", 4)) { p += 4; }
        else
        {
            char* stop = nullptr;
            std::string number;
            while (p < end && (isdigit((unsigned char)*p) || strchr("+-.eE", *p))) number += *p++;
            v.kind = JsonValue::Number;
            v.number = strtod(number.c_str(), &stop);
            ok = !number.empty();
        }

        depth--;
        return ok;
    }
};

bool ParseJson(const std::string& text, JsonValue& root)
{
    const char* begin = text.data();

    // UTF-8 BOM
    if (text.size() >= 3 && (unsigned char)begin[0] == 0xEF && (unsigned char)begin[1] == 0xBB && (unsigned char)begin[2] == 0xBF)
    {
        begin += 3;
    }

    JsonReader r{ begin, text.data() + text.size() };
    return r.Read(root);
}


// ------------------------------------------------------------
// Загрузка по HTTP(S) (WinHTTP: перенаправления GitHub на свой CDN он проходит сам) и из локальных файлов
// ------------------------------------------------------------

// sink получает куски; false — прервать. Возвращает пустую строку или текст ошибки
std::wstring StoreFetch(const std::string& url, const std::function<bool(const char*, size_t, uint64_t)>& sink)
{
    std::wstring wide = ToWide(url);

    // локальный файл (проверка каталога без сети, свои сборки)
    if (url.rfind("http://", 0) != 0 && url.rfind("https://", 0) != 0)
    {
        std::wstring path = wide.rfind(L"file:///", 0) == 0 ? wide.substr(8) : wide;
        HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);

        if (f == INVALID_HANDLE_VALUE) return Tx(L"File not found: ", L"Файл не найден: ") + path;

        LARGE_INTEGER size{};
        GetFileSizeEx(f, &size);
        std::vector<char> buffer(1 << 20);
        DWORD n = 0;
        std::wstring error;

        while (ReadFile(f, buffer.data(), (DWORD)buffer.size(), &n, nullptr) && n)
        {
            if (!sink(buffer.data(), n, (uint64_t)size.QuadPart)) { error = L"-"; break; }
        }

        CloseHandle(f);
        return error;
    }

    URL_COMPONENTS parts{ sizeof(parts) };
    wchar_t host[256] = {}, path[4096] = {};
    parts.lpszHostName = host;
    parts.dwHostNameLength = _countof(host);
    parts.lpszUrlPath = path;
    parts.dwUrlPathLength = _countof(path);
    wchar_t extra[2048] = {};
    parts.lpszExtraInfo = extra;
    parts.dwExtraInfoLength = _countof(extra);

    if (!WinHttpCrackUrl(wide.c_str(), 0, 0, &parts)) return Tx(L"Bad address: ", L"Неверный адрес: ") + wide;

    std::wstring object = std::wstring(path) + extra;
    std::wstring error;
    HINTERNET session = WinHttpOpen(L"Dimobox", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);

    if (!session)
    {
        // Windows 7: нет автоматического прокси
        session = WinHttpOpen(L"Dimobox", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    }

    HINTERNET connect = session ? WinHttpConnect(session, host, parts.nPort, 0) : nullptr;
    HINTERNET request = connect ? WinHttpOpenRequest(connect, L"GET", object.c_str(), nullptr, WINHTTP_NO_REFERER,
        WINHTTP_DEFAULT_ACCEPT_TYPES, parts.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0) : nullptr;

    if (session)
    {
        // TLS 1.2 для старых Windows; ожидание ответа — до минуты
        DWORD protocols = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2 | 0x00002000 /* TLS 1.3 */;
        if (!WinHttpSetOption(session, WINHTTP_OPTION_SECURE_PROTOCOLS, &protocols, sizeof(protocols)))
        {
            protocols = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2;
            WinHttpSetOption(session, WINHTTP_OPTION_SECURE_PROTOCOLS, &protocols, sizeof(protocols));
        }
        WinHttpSetTimeouts(session, 15000, 15000, 30000, 60000);
    }

    DWORD status = 0, statusSize = sizeof(status);

    if (!request || !WinHttpSendRequest(request, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !WinHttpReceiveResponse(request, nullptr) ||
        !WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &status, &statusSize, nullptr))
    {
        wchar_t b[64];
        swprintf_s(b, L" (%lu)", GetLastError());
        error = Tx(L"No connection to ", L"Нет связи с ") + std::wstring(host) + b;
    }
    else if (status != 200)
    {
        wchar_t b[96];
        swprintf_s(b, L" %lu", status);
        error = Tx(L"Server answered", L"Сервер ответил") + std::wstring(b) + L": " + wide;
    }
    else
    {
        wchar_t lengthText[32] = {};
        DWORD lengthSize = sizeof(lengthText);
        uint64_t length = 0;

        if (WinHttpQueryHeaders(request, WINHTTP_QUERY_CONTENT_LENGTH, nullptr, lengthText, &lengthSize, nullptr))
        {
            length = _wcstoui64(lengthText, nullptr, 10);
        }

        std::vector<char> buffer(1 << 20);
        DWORD n = 0;

        for (;;)
        {
            if (!WinHttpReadData(request, buffer.data(), (DWORD)buffer.size(), &n))
            {
                error = Tx(L"Connection lost", L"Связь оборвалась");
                break;
            }

            if (!n) break;

            if (!sink(buffer.data(), n, length))
            {
                error = L"-";
                break;
            }
        }
    }

    if (request) WinHttpCloseHandle(request);
    if (connect) WinHttpCloseHandle(connect);
    if (session) WinHttpCloseHandle(session);

    return error;
}


// ------------------------------------------------------------
// Каталог
// ------------------------------------------------------------

std::string StoreUrl()
{
    wchar_t env[2048] = {};

    if (GetEnvironmentVariableW(L"DIMOBOX_STORE_URL", env, _countof(env)) && env[0])
    {
        return ToUtf8(env);
    }

    wchar_t value[2048] = {};
    DWORD size = sizeof(value) - sizeof(wchar_t);
    DWORD type = 0;
    HKEY key;

    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Dimobox", 0, KEY_READ, &key) == ERROR_SUCCESS)
    {
        bool found = RegQueryValueExW(key, L"StoreUrl", nullptr, &type, (BYTE*)value, &size) == ERROR_SUCCESS && type == REG_SZ && value[0];
        RegCloseKey(key);
        if (found) return ToUtf8(value);
    }

    return ToUtf8(StoreDefaultUrl);
}

// адрес куска относительно адреса каталога: "win98.zip" рядом с catalog.json
std::string StoreResolve(const std::string& base, const std::string& url)
{
    if (url.find("://") != std::string::npos || (url.size() > 1 && url[1] == ':')) return url;

    size_t slash = base.find_last_of("/\\");
    return slash == std::string::npos ? url : base.substr(0, slash + 1) + url;
}

void StoreLoadCatalog(std::shared_ptr<StoreShared> shared)
{
    std::vector<StoreItem> items;
    std::vector<std::string> queue{ StoreUrl() };
    std::vector<std::string> seen;
    std::wstring firstError;

    // основной каталог и каталоги сообщества из "sources" (не больше 16, без повторов)
    while (!queue.empty() && seen.size() < 16 && !shared->cancel)
    {
        std::string url = queue.front();
        queue.erase(queue.begin());

        if (std::find(seen.begin(), seen.end(), url) != seen.end()) continue;
        seen.push_back(url);

        std::string text;
        std::wstring error = StoreFetch(url, [&](const char* data, size_t n, uint64_t)
        {
            text.append(data, n);
            return text.size() < (8u << 20) && !shared->cancel;
        });

        JsonValue root;

        if (error.empty() && !ParseJson(text, root))
        {
            error = Tx(L"Catalog is damaged: ", L"Каталог повреждён: ") + ToWide(url);
        }

        if (!error.empty())
        {
            if (firstError.empty()) firstError = error;
            continue;
        }

        std::string source = root.Str("name");

        if (const JsonValue* list = root.Get("items"))
        {
            for (const JsonValue& v : list->items)
            {
                StoreItem it;
                it.id = v.Str("id");
                it.title = v.Str("title");
                it.os = v.Str("os");
                it.author = v.Str("author");
                it.description = v.Str("description");
                it.descriptionRu = v.Str("description_ru");
                it.sha256 = v.Str("sha256");
                it.size = v.Num("size");
                it.unpacked = v.Num("unpacked");
                it.source = source;

                if (const JsonValue* parts = v.Get("parts"))
                {
                    for (const JsonValue& p : parts->items)
                    {
                        if (p.kind == JsonValue::String) it.parts.push_back(StoreResolve(url, p.text));
                    }
                }
                else if (!v.Str("url").empty())
                {
                    it.parts.push_back(StoreResolve(url, v.Str("url")));
                }

                if (!it.title.empty() && !it.parts.empty()) items.push_back(std::move(it));
            }
        }

        if (const JsonValue* sources = root.Get("sources"))
        {
            for (const JsonValue& s : sources->items)
            {
                if (s.kind == JsonValue::String) queue.push_back(StoreResolve(url, s.text));
            }
        }
    }

    {
        std::lock_guard<std::mutex> guard(shared->lock);
        shared->items = std::move(items);
        shared->error = shared->items.empty() ? (firstError.empty() ? std::wstring(Tx(L"The catalog is empty.", L"Каталог пуст.")) : firstError) : L"";
    }

    if (HWND h = shared->hwnd) PostMessageW(h, WmStoreCatalog, 0, 0);
}


// ------------------------------------------------------------
// Скачивание и установка машины
// ------------------------------------------------------------

std::wstring StoreSizeText(uint64_t bytes)
{
    wchar_t b[64];

    if (bytes >= (1ull << 30)) swprintf_s(b, L"%.1f %s", bytes / (double)(1ull << 30), Tx(L"GB", L"ГБ"));
    else if (bytes >= (1ull << 20)) swprintf_s(b, L"%llu %s", bytes >> 20, Tx(L"MB", L"МБ"));
    else swprintf_s(b, L"%llu %s", bytes >> 10, Tx(L"KB", L"КБ"));

    return b;
}

// название системы для значка машины (как в шаблонах формы «Новая машина»)
std::string StoreIconName(const std::string& os)
{
    static const std::pair<const char*, const char*> names[] =
    {
        { "dos", "MS-DOS" }, { "win95", "Windows 95" }, { "win98", "Windows 98" }, { "winme", "Windows ME" },
        { "win2000", "Windows 2000" }, { "xp", "Windows XP" }, { "vista", "Windows Vista" }, { "win7", "Windows 7" },
        { "win8", "Windows 8" }, { "win10", "Windows 10" }, { "win11", "Windows 11" }, { "linux", "Linux" }, { "core", "Dimobox Core" },
    };

    for (const auto& n : names)
    {
        if (os == n.first) return n.second;
    }

    return std::string();
}

void StoreReport(StoreShared& s, const std::wstring& phase, uint64_t done, uint64_t total)
{
    {
        std::lock_guard<std::mutex> guard(s.lock);
        s.phase = phase;
        s.done = done;
        s.total = total;
    }

    if (HWND h = s.hwnd) PostMessageW(h, WmStoreProgress, 0, 0);
}

void StoreInstall(std::shared_ptr<StoreShared> shared, StoreItem item)
{
    StoreShared& s = *shared;
    fs::path root = VmsDir();
    std::error_code ec;
    wchar_t stamp[32];
    swprintf_s(stamp, L"%llu", (unsigned long long)GetTickCount64());
    fs::path archive = root / (std::wstring(L".store-") + stamp + L".zip");
    fs::path temp = root / (std::wstring(L".store-") + stamp);
    std::wstring result;
    bool ok = false;

    // место: архив + распакованная машина
    ULARGE_INTEGER freeBytes{};
    uint64_t need = item.size + (item.unpacked ? item.unpacked : item.size * 2) + (64ull << 20);

    if (GetDiskFreeSpaceExW(root.wstring().c_str(), &freeBytes, nullptr, nullptr) && item.size && freeBytes.QuadPart < need)
    {
        result = Tx(L"Not enough free space: need ", L"Мало места на диске: нужно ") + StoreSizeText(need) +
            Tx(L", free ", L", свободно ") + StoreSizeText(freeBytes.QuadPart);
    }
    else
    {
        // куски подряд в один файл, сразу считается SHA-256
        HANDLE out = CreateFileW(archive.wstring().c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY, nullptr);
        BCRYPT_ALG_HANDLE alg = nullptr;
        BCRYPT_HASH_HANDLE hash = nullptr;

        if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) == 0)
        {
            BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0);
        }

        uint64_t done = 0;
        std::wstring error = out == INVALID_HANDLE_VALUE ? Tx(L"Cannot create file ", L"Не удалось создать файл ") + archive.wstring() : L"";

        for (size_t i = 0; i < item.parts.size() && error.empty(); i++)
        {
            uint64_t before = done;
            DWORD lastTick = 0;

            error = StoreFetch(item.parts[i], [&](const char* data, size_t n, uint64_t length)
            {
                DWORD written = 0;
                if (!WriteFile(out, data, (DWORD)n, &written, nullptr) || written != n) return false;
                if (hash) BCryptHashData(hash, (PUCHAR)data, (ULONG)n, 0);
                done += n;

                DWORD now = GetTickCount();
                if (now - lastTick > 150)
                {
                    lastTick = now;
                    uint64_t total = item.size ? item.size : before + length;
                    wchar_t b[64];
                    swprintf_s(b, item.parts.size() > 1 ? L" (%zu/%zu)" : L"", i + 1, item.parts.size());
                    StoreReport(s, Tx(L"Downloading", L"Скачивание") + std::wstring(b), done, total);
                }

                return !s.cancel.load();
            });
        }

        if (out != INVALID_HANDLE_VALUE) CloseHandle(out);

        std::string digest;

        if (hash)
        {
            unsigned char bytes[32];
            BCryptFinishHash(hash, bytes, 32, 0);
            BCryptDestroyHash(hash);

            for (unsigned char b : bytes)
            {
                char h[3];
                sprintf_s(h, "%02x", b);
                digest += h;
            }
        }

        if (alg) BCryptCloseAlgorithmProvider(alg, 0);

        std::string expected = item.sha256;
        std::transform(expected.begin(), expected.end(), expected.begin(), [](char c) { return (char)tolower((unsigned char)c); });

        if (s.cancel)
        {
            result = Tx(L"Cancelled.", L"Отменено.");
        }
        else if (!error.empty())
        {
            result = error;
        }
        else if (!expected.empty() && !digest.empty() && expected != digest)
        {
            result = Tx(L"The download is damaged (SHA-256 does not match). Try again.", L"Файл скачался с ошибкой (SHA-256 не совпадает). Попробуйте ещё раз.");
        }
        else
        {
            // распаковка: tar.exe из System32 (Windows 10 1803+)
            StoreReport(s, Tx(L"Unpacking (this can take a few minutes)", L"Распаковка (может занять несколько минут)"), 0, 0);
            fs::create_directories(temp, ec);

            wchar_t system[MAX_PATH] = {};
            GetSystemDirectoryW(system, MAX_PATH);
            std::wstring command = L"\"" + std::wstring(system) + L"\\tar.exe\" -xf \"" + archive.wstring() + L"\" -C \"" + temp.wstring() + L"\"";
            STARTUPINFOW si{ sizeof(si) };
            PROCESS_INFORMATION pi{};
            DWORD code = 1;

            if (CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi))
            {
                while (WaitForSingleObject(pi.hProcess, 200) == WAIT_TIMEOUT)
                {
                    if (s.cancel) TerminateProcess(pi.hProcess, 1);
                }

                GetExitCodeProcess(pi.hProcess, &code);
                CloseHandle(pi.hProcess);
                CloseHandle(pi.hThread);
            }
            else
            {
                result = Tx(L"tar.exe not found: unpacking needs Windows 10 or newer. The archive is kept: ", L"Нет tar.exe: распаковка нужна Windows 10 и новее. Архив оставлен: ") + archive.wstring();
            }

            // папка машины: vm.cfg в корне архива или во вложенной папке
            fs::path folder;

            if (code == 0)
            {
                if (fs::exists(temp / VmConfigName, ec)) folder = temp;
                else
                {
                    for (auto it = fs::recursive_directory_iterator(temp, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec))
                    {
                        if (it->path().filename() == VmConfigName && it.depth() <= 2)
                        {
                            folder = it->path().parent_path();
                            break;
                        }
                    }
                }
            }

            if (s.cancel)
            {
                result = Tx(L"Cancelled.", L"Отменено.");
            }
            else if (code != 0)
            {
                if (result.empty()) result = Tx(L"Could not unpack the archive.", L"Не удалось распаковать архив.");
            }
            else if (folder.empty())
            {
                result = Tx(L"There is no virtual machine in the archive (vm.cfg not found).", L"В архиве нет виртуальной машины (не найден vm.cfg).");
            }
            else
            {
                // своё имя и значок системы, папка без повторов
                VmConfig config;
                std::string cfgPath = ToUtf8((folder / VmConfigName).wstring());
                VmConfig::Load(cfgPath, config);

                if (config.name.empty() || config.name == "New VM") config.name = item.title;
                if (config.icon.empty()) config.icon = StoreIconName(item.os);
                if (config.machine.empty() || config.machine == "dimobox") config.machine = item.os == "core" ? "dimobox" : "pc";

                config.Save(cfgPath);

                std::wstring base = ToWide(config.name);

                for (wchar_t& c : base)
                {
                    if (wcschr(L"\\/:*?\"<>|", c)) c = L'_';
                }

                fs::path target = root / base;

                for (int n = 2; fs::exists(target, ec); n++)
                {
                    target = root / (base + L" " + std::to_wstring(n));
                }

                fs::rename(folder, target, ec);

                if (ec)
                {
                    result = Tx(L"Cannot move the machine to ", L"Не удалось перенести машину в ") + target.wstring();
                }
                else
                {
                    ok = true;
                    result = target.filename().wstring();
                }
            }
        }
    }

    // временные файлы: архив оставляется только при отсутствии tar.exe
    if (ok || result.find(archive.wstring()) == std::wstring::npos) fs::remove(archive, ec);
    fs::remove_all(temp, ec);

    {
        std::lock_guard<std::mutex> guard(s.lock);
        s.ok = ok;
        s.result = result;
    }

    if (HWND h = s.hwnd) PostMessageW(h, WmStoreDone, 0, 0);
}


// ------------------------------------------------------------
// Окно магазина
// ------------------------------------------------------------

void StoreSetBusy(StoreState* st, bool busy)
{
    st->busy = busy;
    EnableWindow(st->get, !busy && ListView_GetSelectedCount(st->list) > 0);
    EnableWindow(st->reload, !busy);
    EnableWindow(st->list, !busy);
    SetDlgItemTextW(GetParent(st->list), IdStoreClose, busy ? Tx(L"Cancel", L"Отмена", L"Скасувати") : Tx(L"Close", L"Закрыть", L"Закрити"));
}

void StoreShowInfo(StoreState* st)
{
    int index = ListView_GetNextItem(st->list, -1, LVNI_SELECTED);
    std::wstring text;

    std::lock_guard<std::mutex> guard(st->shared->lock);

    if (index >= 0 && index < (int)st->shared->items.size())
    {
        const StoreItem& it = st->shared->items[index];
        bool russian = Lang::Current() == 1 || Lang::Current() == 2;
        text = ToWide(russian && !it.descriptionRu.empty() ? it.descriptionRu : it.description);

        if (it.unpacked)
        {
            text += std::wstring(L"\r\n") + Tx(L"Needs on disk: ", L"Займёт на диске: ") + StoreSizeText(it.unpacked);
        }
    }
    else if (!st->shared->error.empty())
    {
        text = st->shared->error;
    }

    SetWindowTextW(st->info, text.c_str());

    if (!st->busy) EnableWindow(st->get, index >= 0);
}

void StoreStartCatalog(StoreState* st)
{
    ListView_DeleteAllItems(st->list);
    SetWindowTextW(st->status, Tx(L"Loading the catalog...", L"Загрузка каталога...", L"Завантаження каталогу..."));
    SetWindowTextW(st->info, L"");
    SendMessageW(st->progress, PBM_SETPOS, 0, 0);
    StoreSetBusy(st, true);
    std::thread(StoreLoadCatalog, st->shared).detach();
}

LRESULT CALLBACK StoreProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam)
{
    StoreState* st = (StoreState*)GetWindowLongPtrW(hwnd, GWLP_USERDATA);

    switch (message)
    {
    case WM_CREATE:
    {
        st = (StoreState*)((CREATESTRUCTW*)lParam)->lpCreateParams;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)st);
        st->shared->hwnd = hwnd;

        float k = gScale;
        auto S = [k](int v) { return (int)(v * k); };

        RECT rc;
        GetClientRect(hwnd, &rc);
        int w = rc.right, h = rc.bottom;

        HWND title = CreateWindowExW(0, L"STATIC", Tx(L"Ready machines: choose a system and press “Download”. It is created by itself.",
            L"Готовые машины: выберите систему и нажмите «Скачать» — машина создастся сама.", L"Готові машини: виберіть систему й натисніть «Завантажити» — машина створиться сама."),
            WS_CHILD | WS_VISIBLE, S(12), S(10), w - S(24), S(20), hwnd, nullptr, nullptr, nullptr);
        SetFont(title);

        st->list = CreateWindowExW(WS_EX_CLIENTEDGE, WC_LISTVIEWW, L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP | LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS,
            S(12), S(34), w - S(24), h - S(190), hwnd, (HMENU)(INT_PTR)IdStoreList, nullptr, nullptr);
        SetFont(st->list);
        ListView_SetExtendedListViewStyle(st->list, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
        SetWindowTheme(st->list, L"Explorer", nullptr);

        const wchar_t* columns[] = { Tx(L"System", L"Система", L"Система"), Tx(L"Download", L"Скачать", L"Завантажити"), Tx(L"Author", L"Автор", L"Автор"), Tx(L"Catalog", L"Каталог", L"Каталог") };
        int widths[] = { w - S(24) - S(330), S(90), S(130), S(100) };

        for (int i = 0; i < 4; i++)
        {
            LVCOLUMNW c{ LVCF_TEXT | LVCF_WIDTH };
            c.pszText = (LPWSTR)columns[i];
            c.cx = widths[i];
            ListView_InsertColumn(st->list, i, &c);
        }

        st->info = CreateWindowExW(0, L"STATIC", L"", WS_CHILD | WS_VISIBLE, S(12), h - S(148), w - S(24), S(48), hwnd, nullptr, nullptr, nullptr);
        SetFont(st->info);

        st->progress = CreateWindowExW(0, PROGRESS_CLASSW, L"", WS_CHILD | WS_VISIBLE | PBS_SMOOTH,
            S(12), h - S(94), w - S(24), S(16), hwnd, nullptr, nullptr, nullptr);
        SendMessageW(st->progress, PBM_SETRANGE32, 0, 1000);

        st->status = CreateWindowExW(0, L"STATIC", L"", WS_CHILD | WS_VISIBLE | SS_ENDELLIPSIS, S(12), h - S(72), w - S(24), S(20), hwnd, nullptr, nullptr, nullptr);
        SetFont(st->status);

        st->get = CreateWindowExW(0, L"BUTTON", Tx(L"Download and create", L"Скачать и создать", L"Завантажити й створити"), WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON,
            w - S(12 + 110 + 8 + 110 + 8 + 180), h - S(42), S(180), S(30), hwnd, (HMENU)(INT_PTR)IdStoreGet, nullptr, nullptr);
        SetFont(st->get);
        st->reload = CreateWindowExW(0, L"BUTTON", Tx(L"Refresh", L"Обновить", L"Оновити"), WS_CHILD | WS_VISIBLE | WS_TABSTOP,
            w - S(12 + 110 + 8 + 110), h - S(42), S(110), S(30), hwnd, (HMENU)(INT_PTR)IdStoreReload, nullptr, nullptr);
        SetFont(st->reload);
        HWND close = CreateWindowExW(0, L"BUTTON", Tx(L"Close", L"Закрыть", L"Закрити"), WS_CHILD | WS_VISIBLE | WS_TABSTOP,
            w - S(12 + 110), h - S(42), S(110), S(30), hwnd, (HMENU)(INT_PTR)IdStoreClose, nullptr, nullptr);
        SetFont(close);

        StoreStartCatalog(st);
        return 0;
    }

    case WmStoreCatalog:
    {
        SendMessageW(st->progress, PBM_SETPOS, 0, 0);

        std::vector<StoreItem> items;
        std::wstring error;

        {
            std::lock_guard<std::mutex> guard(st->shared->lock);
            items = st->shared->items;
            error = st->shared->error;
        }

        for (size_t i = 0; i < items.size(); i++)
        {
            std::wstring cells[4] = { ToWide(items[i].title), items[i].size ? StoreSizeText(items[i].size) : L"?", ToWide(items[i].author), ToWide(items[i].source) };
            LVITEMW it{ LVIF_TEXT };
            it.iItem = (int)i;
            it.pszText = cells[0].data();
            ListView_InsertItem(st->list, &it);

            for (int c = 1; c < 4; c++)
            {
                ListView_SetItemText(st->list, (int)i, c, cells[c].data());
            }
        }

        wchar_t b[96];
        swprintf_s(b, Tx(L"Systems in the catalog: %zu", L"Систем в каталоге: %zu", L"Систем у каталозі: %zu"), items.size());
        SetWindowTextW(st->status, items.empty() ? error.c_str() : b);
        StoreSetBusy(st, false);

        if (!items.empty())
        {
            ListView_SetItemState(st->list, 0, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
        }

        StoreShowInfo(st);
        return 0;
    }

    case WmStoreProgress:
    {
        std::wstring phase;
        uint64_t done, total;

        {
            std::lock_guard<std::mutex> guard(st->shared->lock);
            phase = st->shared->phase;
            done = st->shared->done;
            total = st->shared->total;
        }

        if (total)
        {
            phase += L": " + StoreSizeText(done) + L" / " + StoreSizeText(total);
            SendMessageW(st->progress, PBM_SETPOS, (WPARAM)(std::min<uint64_t>(done, total) * 1000 / total), 0);
        }
        else
        {
            SendMessageW(st->progress, PBM_SETPOS, 1000, 0);
        }

        SetWindowTextW(st->status, phase.c_str());
        return 0;
    }

    case WmStoreDone:
    {
        bool ok;
        std::wstring result;

        {
            std::lock_guard<std::mutex> guard(st->shared->lock);
            ok = st->shared->ok;
            result = st->shared->result;
        }

        st->shared->cancel = false;
        StoreSetBusy(st, false);
        SendMessageW(st->progress, PBM_SETPOS, ok ? 1000 : 0, 0);

        if (ok)
        {
            st->created = true;
            SetWindowTextW(st->status, (Tx(L"Created: ", L"Создана машина: ", L"Створено машину: ") + result).c_str());
            ScanVms();
            RefreshList();
            MessageBoxW(hwnd, (Tx(L"The machine is ready: ", L"Машина готова: ", L"Машина готова: ") + result).c_str(), L"Dimobox Virtual PC", MB_ICONINFORMATION);
        }
        else
        {
            SetWindowTextW(st->status, result.c_str());

            if (result != Tx(L"Cancelled.", L"Отменено."))
            {
                MessageBoxW(hwnd, result.c_str(), L"Dimobox Virtual PC", MB_ICONWARNING);
            }
        }

        return 0;
    }

    case WM_NOTIFY:
    {
        NMHDR* n = (NMHDR*)lParam;

        if (st && n->idFrom == IdStoreList)
        {
            if (n->code == LVN_ITEMCHANGED) StoreShowInfo(st);
            if (n->code == NM_DBLCLK && !st->busy) PostMessageW(hwnd, WM_COMMAND, IdStoreGet, 0);
        }

        break;
    }

    case WM_COMMAND:
        if (!st) break;

        switch (LOWORD(wParam))
        {
        case IdStoreGet:
        {
            int index = ListView_GetNextItem(st->list, -1, LVNI_SELECTED);
            StoreItem item;

            {
                std::lock_guard<std::mutex> guard(st->shared->lock);
                if (st->busy || index < 0 || index >= (int)st->shared->items.size()) return 0;
                item = st->shared->items[index];
            }

            std::wstring ask = Tx(L"Download “", L"Скачать «") + ToWide(item.title) + Tx(L"”", L"»") +
                (item.size ? L" (" + StoreSizeText(item.size) + L")" : L"") + Tx(L" and create a machine?", L" и создать машину?");

            if (MessageBoxW(hwnd, ask.c_str(), L"Dimobox Virtual PC", MB_YESNO | MB_ICONQUESTION) != IDYES) return 0;

            st->shared->cancel = false;
            StoreSetBusy(st, true);
            SendMessageW(st->progress, PBM_SETPOS, 0, 0);
            SetWindowTextW(st->status, Tx(L"Connecting...", L"Подключение...", L"Підключення..."));
            std::thread(StoreInstall, st->shared, item).detach();
            return 0;
        }

        case IdStoreReload:
            if (!st->busy) StoreStartCatalog(st);
            return 0;

        case IdStoreClose:
        case IDCANCEL:
            if (st->busy)
            {
                st->shared->cancel = true;
                SetWindowTextW(st->status, Tx(L"Cancelling...", L"Отмена...", L"Скасування..."));
                return 0;
            }

            DestroyWindow(hwnd);
            return 0;
        }

        break;

    case WM_CLOSE:
        if (st && st->busy)
        {
            if (MessageBoxW(hwnd, Tx(L"Stop the download?", L"Прервать скачивание?", L"Перервати завантаження?"), L"Dimobox Virtual PC", MB_YESNO | MB_ICONQUESTION) != IDYES) return 0;
            st->shared->cancel = true;
        }

        DestroyWindow(hwnd);
        return 0;

    case WM_DESTROY:
        if (st) st->shared->hwnd = nullptr;
        break;
    }

    return DefWindowProcW(hwnd, message, wParam, lParam);
}

void StoreWindow(HWND owner)
{
    static bool registered = false;

    if (!registered)
    {
        WNDCLASSEXW c{ sizeof(c) };
        c.lpfnWndProc = StoreProc;
        c.hInstance = GetModuleHandleW(nullptr);
        c.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        c.hIcon = LoadIconW(c.hInstance, MAKEINTRESOURCEW(1));
        c.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
        c.lpszClassName = StoreClass;
        registered = RegisterClassExW(&c) != 0;
    }

    StoreState state;
    float k = gScale;
    int w = (int)(720 * k), h = (int)(520 * k);
    int x, y;

    CenterOn(owner, x, y, w, h);

    HWND form = CreateWindowExW(WS_EX_DLGMODALFRAME, StoreClass, Tx(L"OS store", L"Магазин ОС", L"Магазин ОС"),
        WS_POPUP | WS_CAPTION | WS_SYSMENU, x, y, w, h, owner, nullptr, GetModuleHandleW(nullptr), &state);

    if (form)
    {
        RunModal(owner, form);
    }

    // фоновая работа могла остаться (отмена): она держит своё shared и окно больше не трогает
    state.shared->cancel = true;
}
