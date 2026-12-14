#include "PcIsoBuild.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <memory>
#include <vector>


namespace fs = std::filesystem;

namespace
{
    const uint32_t Sector = 2048;

    struct Node
    {
        std::string isoName;            // ИМЯ.РАС;1 (ISO 9660, уровень 1)
        std::u16string jolietName;      // UCS-2, до 64 знаков
        bool directory = false;
        uint64_t size = 0;
        fs::path host;
        std::vector<std::unique_ptr<Node>> children;
        Node* parent = nullptr;

        // раскладка
        uint32_t isoExtent = 0;
        uint32_t isoBytes = 0;
        uint32_t jolietExtent = 0;
        uint32_t jolietBytes = 0;
        uint32_t dataExtent = 0;
        int number = 0;                 // номер в таблице путей (с 1)
    };

    std::u16string Utf16(const fs::path& p)
    {
        std::wstring w = p.wstring();

        return std::u16string(w.begin(), w.end());
    }

    // имя ISO 9660: A-Z 0-9 _, 8.3 для файлов, 8 для папок; занятые — ИМЯ~N
    std::string IsoName(const std::string& utf8, bool directory, const std::vector<std::string>& taken)
    {
        std::string base;
        std::string ext;

        size_t dot = directory ? std::string::npos : utf8.find_last_of('.');
        std::string b = dot == std::string::npos ? utf8 : utf8.substr(0, dot);
        std::string e = dot == std::string::npos ? "" : utf8.substr(dot + 1);

        auto clean = [](const std::string& s, size_t limit)
        {
            std::string out;

            for (char c : s)
            {
                unsigned char u = (unsigned char)c;

                if (std::isalnum(u) && u < 128)
                {
                    out += (char)std::toupper(u);
                }
                else if (c == '_' || c == '-' || c == ' ')
                {
                    out += '_';
                }

                if (out.size() == limit)
                {
                    break;
                }
            }

            return out;
        };

        base = clean(b, 8);
        ext = clean(e, 3);

        if (base.empty())
        {
            base = directory ? "DIR" : "FILE";
        }

        auto full = [&](const std::string& n) { return directory ? n : n + "." + ext + ";1"; };

        std::string name = full(base);

        for (int n = 1; std::find(taken.begin(), taken.end(), name) != taken.end() && n < 100000; n++)
        {
            std::string suffix = "~" + std::to_string(n);

            name = full(base.substr(0, 8 - std::min<size_t>(8, suffix.size())) + suffix);
        }

        return name;
    }

    void Scan(Node& dir, int depth)
    {
        std::error_code ec;
        std::vector<std::string> taken;

        if (depth > 7)
        {
            return;         // ISO 9660: не глубже 8 уровней
        }

        for (const fs::directory_entry& e : fs::directory_iterator(dir.host, ec))
        {
            auto node = std::make_unique<Node>();

            node->host = e.path();
            node->directory = e.is_directory(ec);
            node->parent = &dir;

            if (!node->directory && !e.is_regular_file(ec))
            {
                continue;
            }

            node->size = node->directory ? 0 : e.file_size(ec);

            if (node->size >= 0xFFFFFFFFull)
            {
                continue;       // файлы от 4 ГБ в ISO 9660 не помещаются одним экстентом
            }

            std::u8string u8 = e.path().filename().u8string();
            std::string utf8(reinterpret_cast<const char*>(u8.data()), u8.size());

            node->isoName = IsoName(utf8, node->directory, taken);
            taken.push_back(node->isoName);

            node->jolietName = Utf16(e.path().filename());

            if (node->jolietName.size() > 64)
            {
                node->jolietName.resize(64);
            }

            if (!node->directory)
            {
                node->jolietName += u";1";
            }

            if (node->directory)
            {
                Scan(*node, depth + 1);
            }

            dir.children.push_back(std::move(node));
        }
    }

    void Both32(uint8_t* p, uint32_t v)
    {
        for (int i = 0; i < 4; i++)
        {
            p[i] = (uint8_t)(v >> (8 * i));
            p[7 - i] = (uint8_t)(v >> (8 * i));
        }
    }

    void Both16(uint8_t* p, uint16_t v)
    {
        p[0] = (uint8_t)v;
        p[1] = (uint8_t)(v >> 8);
        p[2] = (uint8_t)(v >> 8);
        p[3] = (uint8_t)v;
    }

    void Padded(uint8_t* p, const char* text, int size)
    {
        for (int i = 0; i < size; i++)
        {
            p[i] = *text ? (uint8_t)*text++ : ' ';
        }
    }

    void Date7(uint8_t* p)
    {
        std::time_t now = std::time(nullptr);
        std::tm t = {};

        localtime_s(&t, &now);

        p[0] = (uint8_t)t.tm_year;
        p[1] = (uint8_t)(t.tm_mon + 1);
        p[2] = (uint8_t)t.tm_mday;
        p[3] = (uint8_t)t.tm_hour;
        p[4] = (uint8_t)t.tm_min;
        p[5] = (uint8_t)t.tm_sec;
        p[6] = 0;
    }

    // запись каталога; name — байты имени (для Joliet — UCS-2 BE)
    std::vector<uint8_t> Record(uint32_t extent, uint32_t size, bool directory, const std::vector<uint8_t>& name)
    {
        size_t length = 33 + name.size() + (name.size() % 2 == 0 ? 1 : 0);
        std::vector<uint8_t> r(length, 0);

        r[0] = (uint8_t)length;
        Both32(&r[2], extent);
        Both32(&r[10], size);
        Date7(&r[18]);
        r[25] = directory ? 0x02 : 0x00;
        Both16(&r[28], 1);
        r[32] = (uint8_t)name.size();
        std::memcpy(&r[33], name.data(), name.size());

        return r;
    }

    std::vector<uint8_t> NameBytes(const Node& n, bool joliet)
    {
        if (!joliet)
        {
            return std::vector<uint8_t>(n.isoName.begin(), n.isoName.end());
        }

        std::vector<uint8_t> out;

        for (char16_t c : n.jolietName)
        {
            out.push_back((uint8_t)(c >> 8));
            out.push_back((uint8_t)c);
        }

        return out;
    }

    // каталог целиком (записи не пересекают границы секторов)
    std::vector<uint8_t> DirectoryBytes(const Node& dir, bool joliet)
    {
        std::vector<std::vector<uint8_t>> records;

        uint32_t selfExtent = joliet ? dir.jolietExtent : dir.isoExtent;
        uint32_t selfBytes = joliet ? dir.jolietBytes : dir.isoBytes;
        const Node& up = dir.parent ? *dir.parent : dir;

        records.push_back(Record(selfExtent, selfBytes, true, { 0x00 }));
        records.push_back(Record(joliet ? up.jolietExtent : up.isoExtent, joliet ? up.jolietBytes : up.isoBytes, true, { 0x01 }));

        std::vector<const Node*> sorted;

        for (const auto& c : dir.children)
        {
            sorted.push_back(c.get());
        }

        std::sort(sorted.begin(), sorted.end(), [&](const Node* a, const Node* b)
        {
            return joliet ? a->jolietName < b->jolietName : a->isoName < b->isoName;
        });

        for (const Node* c : sorted)
        {
            uint32_t extent = c->directory ? (joliet ? c->jolietExtent : c->isoExtent) : c->dataExtent;
            uint32_t size = c->directory ? (joliet ? c->jolietBytes : c->isoBytes) : (uint32_t)c->size;

            records.push_back(Record(extent, size, c->directory, NameBytes(*c, joliet)));
        }

        std::vector<uint8_t> out;

        for (const auto& r : records)
        {
            size_t used = out.size() % Sector;

            if (used + r.size() > Sector)
            {
                out.resize(out.size() + (Sector - used), 0);
            }

            out.insert(out.end(), r.begin(), r.end());
        }

        out.resize(((out.size() + Sector - 1) / Sector) * Sector, 0);

        return out;
    }

    void Directories(Node& n, std::vector<Node*>& out)
    {
        // в ширину: порядок таблицы путей
        std::vector<Node*> queue = { &n };

        for (size_t i = 0; i < queue.size(); i++)
        {
            out.push_back(queue[i]);

            std::vector<Node*> dirs;

            for (auto& c : queue[i]->children)
            {
                if (c->directory)
                {
                    dirs.push_back(c.get());
                }
            }

            std::sort(dirs.begin(), dirs.end(), [](Node* a, Node* b) { return a->isoName < b->isoName; });

            queue.insert(queue.end(), dirs.begin(), dirs.end());
        }
    }

    void Files(Node& n, std::vector<Node*>& out)
    {
        for (auto& c : n.children)
        {
            if (c->directory)
            {
                Files(*c, out);
            }
            else
            {
                out.push_back(c.get());
            }
        }
    }

    std::vector<uint8_t> PathTable(const std::vector<Node*>& dirs, bool joliet, bool bigEndian)
    {
        std::vector<uint8_t> out;

        for (const Node* d : dirs)
        {
            std::vector<uint8_t> name = d->parent ? NameBytes(*d, joliet) : std::vector<uint8_t>{ 0x00 };
            uint32_t extent = joliet ? d->jolietExtent : d->isoExtent;
            uint16_t parent = (uint16_t)(d->parent ? d->parent->number : 1);

            out.push_back((uint8_t)name.size());
            out.push_back(0);

            for (int i = 0; i < 4; i++)
            {
                out.push_back((uint8_t)(bigEndian ? extent >> (8 * (3 - i)) : extent >> (8 * i)));
            }

            out.push_back((uint8_t)(bigEndian ? parent >> 8 : parent));
            out.push_back((uint8_t)(bigEndian ? parent : parent >> 8));
            out.insert(out.end(), name.begin(), name.end());

            if (name.size() % 2)
            {
                out.push_back(0);
            }
        }

        return out;
    }

    void Descriptor(uint8_t* p, bool joliet, uint32_t total, uint32_t tableSize, uint32_t tableL, uint32_t tableM,
        const Node& root, const std::string& label)
    {
        p[0] = joliet ? 2 : 1;
        std::memcpy(p + 1, "CD001", 5);
        p[6] = 1;

        Padded(p + 8, "DIMOBOX", 32);

        if (joliet)
        {
            // метка тома в UCS-2 BE, escape-последовательность Joliet уровня 3
            std::memset(p + 40, 0, 32);

            for (size_t i = 0; i < 16; i++)
            {
                char c = i < label.size() ? label[i] : ' ';

                p[40 + i * 2] = 0;
                p[41 + i * 2] = (uint8_t)c;
            }

            p[88] = 0x25;
            p[89] = 0x2F;
            p[90] = 0x45;
        }
        else
        {
            Padded(p + 40, label.c_str(), 32);
        }

        Both32(p + 80, total);
        Both16(p + 120, 1);
        Both16(p + 124, 1);
        Both16(p + 128, (uint16_t)Sector);
        Both32(p + 132, tableSize);

        for (int i = 0; i < 4; i++)
        {
            p[140 + i] = (uint8_t)(tableL >> (8 * i));
            p[148 + i] = (uint8_t)(tableM >> (8 * (3 - i)));
        }

        std::vector<uint8_t> rootRecord = Record(joliet ? root.jolietExtent : root.isoExtent,
            joliet ? root.jolietBytes : root.isoBytes, true, { 0x00 });

        std::memcpy(p + 156, rootRecord.data(), 34);

        Padded(p + 318, "DIMOBOXCORE", 128);

        // даты создания тома: «не указана»
        for (int off : { 813, 830, 847, 864 })
        {
            std::memset(p + off, '0', 16);
            p[off + 16] = 0;
        }

        p[881] = 1;
    }
}



bool BuildFolderIso(const std::string& folder, const std::string& isoPath, std::string& message)
{
    std::error_code ec;

    Node root;

    root.host = fs::path(std::u8string(reinterpret_cast<const char8_t*>(folder.data()), folder.size()));
    root.directory = true;

    if (!fs::is_directory(root.host, ec))
    {
        message = "Folder not found: " + folder;
        return false;
    }

    Scan(root, 0);

    std::vector<Node*> dirs;
    std::vector<Node*> files;

    Directories(root, dirs);
    Files(root, files);

    for (size_t i = 0; i < dirs.size(); i++)
    {
        dirs[i]->number = (int)i + 1;
    }

    // размеры каталогов зависят только от имён: считаем с нулевыми экстентами
    for (Node* d : dirs)
    {
        d->isoBytes = (uint32_t)DirectoryBytes(*d, false).size();
        d->jolietBytes = (uint32_t)DirectoryBytes(*d, true).size();
    }

    // 16 PVD, 17 Joliet SVD, 18 конец, 19.. таблицы путей (4 штуки), затем каталоги ISO, Joliet и данные
    uint32_t tableIso = (uint32_t)PathTable(dirs, false, false).size();
    uint32_t tableJoliet = (uint32_t)PathTable(dirs, true, false).size();
    uint32_t tableIsoSectors = (tableIso + Sector - 1) / Sector;
    uint32_t tableJolietSectors = (tableJoliet + Sector - 1) / Sector;

    uint32_t lba = 19;
    uint32_t isoL = lba; lba += tableIsoSectors;
    uint32_t isoM = lba; lba += tableIsoSectors;
    uint32_t jolL = lba; lba += tableJolietSectors;
    uint32_t jolM = lba; lba += tableJolietSectors;

    for (Node* d : dirs)
    {
        d->isoExtent = lba;
        lba += d->isoBytes / Sector;
    }

    for (Node* d : dirs)
    {
        d->jolietExtent = lba;
        lba += d->jolietBytes / Sector;
    }

    for (Node* f : files)
    {
        f->dataExtent = f->size ? lba : 0;
        lba += (uint32_t)((f->size + Sector - 1) / Sector);
    }

    uint32_t total = lba;

    std::ofstream out(fs::path(std::u8string(reinterpret_cast<const char8_t*>(isoPath.data()), isoPath.size())),
        std::ios::binary | std::ios::trunc);

    if (!out)
    {
        message = "Cannot create " + isoPath;
        return false;
    }

    std::vector<uint8_t> head((size_t)19 * Sector, 0);

    std::string label = root.host.filename().string();

    std::transform(label.begin(), label.end(), label.begin(), [](char c) { return (char)std::toupper((unsigned char)c); });

    if (label.empty())
    {
        label = "DIMOBOX";
    }

    label = label.substr(0, 16);

    Descriptor(&head[16 * Sector], false, total, tableIso, isoL, isoM, root, label);
    Descriptor(&head[17 * Sector], true, total, tableJoliet, jolL, jolM, root, label);

    head[18 * Sector] = 0xFF;
    std::memcpy(&head[18 * Sector + 1], "CD001", 5);
    head[18 * Sector + 6] = 1;

    out.write((const char*)head.data(), (std::streamsize)head.size());

    auto writeTable = [&](const std::vector<uint8_t>& table, uint32_t sectors)
    {
        std::vector<uint8_t> t = table;

        t.resize((size_t)sectors * Sector, 0);
        out.write((const char*)t.data(), (std::streamsize)t.size());
    };

    writeTable(PathTable(dirs, false, false), tableIsoSectors);
    writeTable(PathTable(dirs, false, true), tableIsoSectors);
    writeTable(PathTable(dirs, true, false), tableJolietSectors);
    writeTable(PathTable(dirs, true, true), tableJolietSectors);

    for (Node* d : dirs)
    {
        std::vector<uint8_t> b = DirectoryBytes(*d, false);
        out.write((const char*)b.data(), (std::streamsize)b.size());
    }

    for (Node* d : dirs)
    {
        std::vector<uint8_t> b = DirectoryBytes(*d, true);
        out.write((const char*)b.data(), (std::streamsize)b.size());
    }

    std::vector<char> buffer(1 << 20);

    for (Node* f : files)
    {
        std::ifstream in(f->host, std::ios::binary);
        uint64_t left = f->size;

        while (left > 0)
        {
            size_t chunk = (size_t)std::min<uint64_t>(left, buffer.size());

            if (!in.read(buffer.data(), (std::streamsize)chunk))
            {
                std::memset(buffer.data(), 0, chunk);
                in.clear();
            }

            out.write(buffer.data(), (std::streamsize)chunk);
            left -= chunk;
        }

        uint32_t tail = (uint32_t)(f->size % Sector);

        if (tail)
        {
            std::vector<char> zero(Sector - tail, 0);
            out.write(zero.data(), (std::streamsize)zero.size());
        }
    }

    if (!out)
    {
        message = "Write error: " + isoPath;
        return false;
    }

    message = "CD from folder: " + std::to_string(files.size()) + " files";
    return true;
}
