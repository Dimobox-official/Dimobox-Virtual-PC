#include "PcDesktopApp.h"
#include "PcDesktopWasm.h"
#include "PcDesktopGpu.h"
#include "PcGuiText.h"
#include "PcGuiFont.h"
#include "PcAppCatalog.h"
#include "PcDownload.h"
#include "Lang.h"
#include <set>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>

int RunDesktopAppTests(const std::string& directory)
{
    int failed = 0, passed = 0;
    auto check = [&](bool ok, const char* name)
    {
        std::cout << (ok ? "PASS " : "FAIL ") << name << '\n';
        if (ok) passed++; else failed++;
    };
    auto load = [](PcDesktopApp& app, const std::string& source)
    {
        return app.Load(std::vector<uint8_t>(source.begin(), source.end()));
    };
    {
        std::vector<PcAppEntry> entries;
        std::string error;
        const std::string valid = R"({"schema":1,"items":[{"id":"demo","title":"Demo","version":"1.0","license":"MIT","entry":"demo.dapp","files":[{"name":"demo.dapp","size":3,"url":"https://example.org/demo.dapp","sha256":"ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"}]}]})";
        check(PcParseAppCatalog(valid, entries, error) && entries.size() == 1 && entries[0].Size() == 3, "parse app store catalog");
        check(!PcAppSafePath("../evil") && !PcAppSafePath("a/../../evil") && !PcAppSafePath("C:/evil") && !PcAppSafePath("a\\evil") && PcAppSafePath("assets/demo.wasm"), "store rejects path traversal");
        std::string bad = valid;
        bad.replace(bad.find("https://"), 8, "http://");
        check(!PcParseAppCatalog(bad, entries, error) && entries.empty(), "store rejects unencrypted download");
        bad = valid;
        bad.replace(bad.find("\"size\":3"), 8, "\"size\":-1");
        check(!PcParseAppCatalog(bad, entries, error), "store rejects negative file size");
        const auto temp = std::filesystem::temp_directory_path() / "dimobox-store-sha-test.txt";
        { std::ofstream out(temp, std::ios::binary); out << "abc"; }
        check(PcFileSha256(temp.string()) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", "streaming SHA256 known vector");
        std::filesystem::remove(temp);
    }
    {
        PcDesktopApp app;
        check(load(app, "dimo.title('Demo');n=0;function key(a,s)n=n+a end;function draw(w,h,t)dimo.rect(n,2,w,h,0xabcdef) end"), "load application");
        app.Key(65); app.Draw(320, 200, 10);
        check(app.title == "Demo" && app.commands.size() == 1 && app.commands[0].x == 65 && app.commands[0].color == 0xABCDEF, "keyboard, persistent state and drawing");
    }
    {
        PcDesktopApp app;
        bool touched = false;
        app.write = [&](const std::string&, const std::vector<uint8_t>&) { touched = true; return true; };
        check(load(app, "assert(not dimo.write('../escape.txt','x'));assert(not dimo.write('C:/escape','x'));assert(not dimo.write('/escape','x'));assert(not dimo.write('a\\0b','x'))" ) && !touched, "reject paths outside application folder");
        check(load(app, "assert(os==nil and io==nil and package==nil and debug==nil and load==nil and pcall==nil)"), "no host OS and dynamic code loaders");
    }
    {
        PcDesktopApp app;
        check(!load(app, "while true do end") && app.error.find("instruction limit") != std::string::npos, "infinite loop is interrupted");
    }
    {
        PcDesktopApp app;
        check(!load(app, "local x=string.rep('a',64*1024*1024)"), "memory limit");
    }
    {
        PcDesktopApp app;
        check(!load(app, std::string("\x1bLua", 4)), "reject binary bytecode");
    }
    {
        PcDesktopApp app;
        bool saved = false;
        app.write = [&](const std::string& name, const std::vector<uint8_t>& bytes)
        { saved = name == "test.bin" && bytes == std::vector<uint8_t>({ 0, 255, 42 }); return saved; };
        check(load(app, "assert(dimo.write('test.bin',string.char(0,255,42)))") && saved, "binary document writes");
    }
    if (!directory.empty())
    {
        auto folder = std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(directory.data()), directory.size()));
        auto output = folder / "test-output";
        std::filesystem::create_directories(output);
        for (const auto& file : std::filesystem::directory_iterator(folder))
        {
            if (file.path().extension() != ".dapp") continue;
            std::ifstream input(file.path(), std::ios::binary);
            std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(input)), {});
            PcDesktopApp app;
            app.read = [&](const std::string& name, std::vector<uint8_t>& data)
            {
                std::ifstream in(folder / std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(name.data()), name.size())), std::ios::binary);
                if (!in) return false;
                data.assign(std::istreambuf_iterator<char>(in), {});
                return true;
            };
            app.write = [&](const std::string& name, const std::vector<uint8_t>& data)
            {
                std::ofstream out(output / std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(name.data()), name.size())), std::ios::binary);
                out.write(reinterpret_cast<const char*>(data.data()), (std::streamsize)data.size());
                return out.good();
            };
            bool ok = app.Load(bytes);
            app.Draw(640, 400, 1000);
            app.Key('A'); app.Key(13); app.Key('2'); app.Key(19);
            app.Draw(640, 400, 1100);
            if (app.wasm && app.error.empty())
            {
                for (int frame = 0; frame < 150 && app.error.empty(); frame++)
                {
                    if (frame == 40) app.Key('w');
                    if (frame == 80) app.Key('f');
                    app.Draw(640, 400, 1200 + frame * 33);
                }
                std::set<uint32_t> colors(app.wasm->pixels.begin(), app.wasm->pixels.end());
                ok = ok && colors.size() > 8;
                std::ofstream image(output / (file.path().stem().string() + ".ppm"), std::ios::binary);
                image << "P6\n" << app.wasm->width << ' ' << app.wasm->height << "\n255\n";
                for (uint32_t pixel : app.wasm->pixels)
                {
                    char rgb[] = { (char)(pixel >> 16), (char)(pixel >> 8), (char)pixel };
                    image.write(rgb, 3);
                }
            }
            ok = ok && app.error.empty() && !app.commands.empty();
            check(ok, file.path().filename().string().c_str());
            if (!app.error.empty()) std::cout << app.error << '\n';
        }
    }
    std::cout << passed << " passed, " << failed << " failed\n";
    return failed ? 1 : 0;
}

int SaveDesktopFontSheet(const std::string& path)
{
    const int width = 1050, height = 420;
    std::vector<uint32_t> pixels((size_t)width * height, 0xFFFFFF);
    const char* samples[] = {
        "English: Interface and applications", "Русский: Пример сглаженного текста", "Українська: Ґ, Є, І, Ї — приклад",
        "Deutsch: Größe, Straße, Überprüfung", "Français : caractères et fenêtres", "Español: información, pingüino",
        "Português: aplicações e definições", "Polski: Zażółć gęślą jaźń", "Türkçe: İstanbul, ı, ş, ğ, ç",
        "中文：应用程序与字体", "العربية: مرحباً بالعالم", "עברית: שלום עולם", "हिन्दी: नमस्ते दुनिया"
    };
    const char* names[] = { "Sans serif", "Serif", "Monospace" };
    int failed = 0;
    PcGuiText::Utf8Scope plain;
    for (int family = 0; family < 3; family++)
    {
        PcGuiText::SetFamily(family);
        PcGuiFont::Draw(pixels.data(), width, width, height, family * 350 + 10, 6, names[family], 0x204060, PcGuiFont::Style::Title);
        int row = 0;
        for (const char* sample : samples)
        {
            auto mask = PcGuiText::Get(sample, PcGuiFont::Style::Ui);
            bool good = mask && mask->advance > 0 && std::any_of(mask->alpha.begin(), mask->alpha.end(), [](uint8_t a) { return a > 0 && a < 255; });
            if (!good) failed++;
            PcGuiFont::DrawClipped(pixels.data(), width, width, height, family * 350, 28, 346, height - 28,
                family * 350 + 10, 34 + row++ * 28, sample, 0x142638, PcGuiFont::Style::Ui);
        }
    }
    PcGuiText::SetFamily(0);
    bool mono = PcGuiFont::Width("Cursor 123", PcGuiFont::Style::Mono) == 80;
    if (!mono) failed++;
    std::filesystem::path output(std::u8string(reinterpret_cast<const char8_t*>(path.data()), path.size()));
    std::ofstream image(output, std::ios::binary);
    image << "P6\n" << width << ' ' << height << "\n255\n";
    for (uint32_t p : pixels) { char rgb[] = { (char)(p >> 16), (char)(p >> 8), (char)p }; image.write(rgb, 3); }
    std::cout << "Font masks: " << (39 - failed) << "/39, mono grid " << mono << "\n";
    return failed || !image ? 1 : 0;
}
