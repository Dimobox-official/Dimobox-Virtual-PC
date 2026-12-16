#include "PcGuiText.h"
#include "Lang.h"
#include <algorithm>
#include <map>
#include <mutex>

namespace
{
    std::mutex cacheMutex;
    PcGuiText::Renderer renderer;
    std::map<std::string, std::shared_ptr<PcGuiText::Mask>> cache;
    size_t cacheBytes = 0;
    thread_local int fontFamily = 0;
    void Append(std::string& s, uint32_t c)
    {
        if (c < 0x80) s += (char)c;
        else if (c < 0x800) { s += (char)(0xC0 | (c >> 6)); s += (char)(0x80 | (c & 63)); }
        else { s += (char)(0xE0 | (c >> 12)); s += (char)(0x80 | ((c >> 6) & 63)); s += (char)(0x80 | (c & 63)); }
    }
    bool ValidUtf8(const std::string& s)
    {
        for (size_t i = 0; i < s.size();)
        {
            unsigned c = (uint8_t)s[i++];
            if (c < 128) continue;
            int n = c >= 0xC2 && c <= 0xDF ? 1 : c >= 0xE0 && c <= 0xEF ? 2 : c >= 0xF0 && c <= 0xF4 ? 3 : -1;
            if (n < 0 || i + n > s.size()) return false;
            uint32_t code = c & ((1u << (6 - n)) - 1);
            for (int j = 0; j < n; j++)
            {
                unsigned b = (uint8_t)s[i++];
                if ((b & 0xC0) != 0x80) return false;
                code = (code << 6) | (b & 63);
            }
            if (code > 0x10FFFF || (code >= 0xD800 && code <= 0xDFFF) ||
                (n == 1 && code < 128) || (n == 2 && code < 0x800) || (n == 3 && code < 0x10000)) return false;
        }
        return true;
    }
    // Соответствие CP437, кириллица в текстах интерфейса накладывается отдельно.
    const uint16_t Extended[128] = {
        0x00C7,0x00FC,0x00E9,0x00E2,0x00E4,0x00E0,0x00E5,0x00E7,0x00EA,0x00EB,0x00E8,0x00EF,0x00EE,0x00EC,0x00C4,0x00C5,
        0x00C9,0x00E6,0x00C6,0x00F4,0x00F6,0x00F2,0x00FB,0x00F9,0x00FF,0x00D6,0x00DC,0x00A2,0x00A3,0x00A5,0x20A7,0x0192,
        0x00E1,0x00ED,0x00F3,0x00FA,0x00F1,0x00D1,0x00AA,0x00BA,0x00BF,0x2310,0x00AC,0x00BD,0x00BC,0x00A1,0x00AB,0x00BB,
        0x2591,0x2592,0x2593,0x2502,0x2524,0x2561,0x2562,0x2556,0x2555,0x2563,0x2551,0x2557,0x255D,0x255C,0x255B,0x2510,
        0x2514,0x2534,0x252C,0x251C,0x2500,0x253C,0x255E,0x255F,0x255A,0x2554,0x2569,0x2566,0x2560,0x2550,0x256C,0x2567,
        0x2568,0x2564,0x2565,0x2559,0x2558,0x2552,0x2553,0x256B,0x256A,0x2518,0x250C,0x2588,0x2584,0x258C,0x2590,0x2580,
        0x03B1,0x00DF,0x0393,0x03C0,0x03A3,0x03C3,0x00B5,0x03C4,0x03A6,0x0398,0x03A9,0x03B4,0x221E,0x03C6,0x03B5,0x2229,
        0x2261,0x00B1,0x2265,0x2264,0x2320,0x2321,0x00F7,0x2248,0x00B0,0x2219,0x00B7,0x221A,0x207F,0x00B2,0x25A0,0x00A0
    };
    const uint16_t Symbols[32] = { 0x20,0x263A,0x263B,0x2665,0x2666,0x2663,0x2660,0x2022,0x25D8,0x25CB,0x25D9,0x2642,0x2640,0x266A,0x266B,0x263C,
        0x25BA,0x25C4,0x2195,0x203C,0x00B6,0x00A7,0x25AC,0x21A8,0x2191,0x2193,0x2192,0x2190,0x221F,0x2194,0x25B2,0x25BC };
}

bool& PcGuiText::RawUtf8() { static thread_local bool value = false; return value; }
void PcGuiText::SetFamily(int family) { fontFamily = std::clamp(family, 0, 2); }
int PcGuiText::Family() { return fontFamily; }
void PcGuiText::SetRenderer(Renderer value)
{
    std::lock_guard<std::mutex> lock(cacheMutex);
    renderer = std::move(value); cache.clear(); cacheBytes = 0;
}

std::string PcGuiText::Utf8(const std::string& source)
{
    if (RawUtf8()) return source;
    std::string text = PcGuiFont::Plain() ? source : Lang::TrText(source);
    bool controls = std::any_of(text.begin(), text.end(), [](char c) { return (uint8_t)c < 32; });
    if (!PcGuiFont::Plain() && ValidUtf8(text) && !controls) return text;
    if (!PcGuiFont::Plain() && text != source && ValidUtf8(text)) return text;
    std::string out;
    for (uint8_t c : text)
    {
        uint32_t code = c < 32 ? Symbols[c] : c < 128 ? c : Extended[c - 128];
        if (Lang::NeedsCyrillic())
        {
            if (c >= 0x80 && c <= 0x9F) code = 0x410 + c - 0x80;
            else if (c >= 0xA0 && c <= 0xAF) code = 0x430 + c - 0xA0;
            else if (c >= 0xE0 && c <= 0xEF) code = 0x440 + c - 0xE0;
            else if (c >= 0xF0 && c <= 0xF9)
            {
                const uint16_t letters[] = { 0x401,0x451,0x404,0x454,0x407,0x457,0x406,0x456,0x490,0x491 };
                code = letters[c - 0xF0];
            }
        }
        Append(out, code);
    }
    return out;
}

std::shared_ptr<const PcGuiText::Mask> PcGuiText::Get(const std::string& source, PcGuiFont::Style style)
{
    std::string text = Utf8(source);
    if (text.empty() || text.size() > 8192) return {};
    std::string key = std::to_string(fontFamily) + ':' + std::to_string((int)style) + ':' + text;
    std::lock_guard<std::mutex> lock(cacheMutex);
    auto found = cache.find(key);
    if (found != cache.end()) return found->second;
    auto mask = std::make_shared<Mask>();
    bool ok = renderer ? renderer(text, style, fontFamily, *mask) : RenderWindows(text, style, fontFamily, *mask);
    if (!ok || mask->width < 0 || mask->width > 4096 || mask->height < 0 || mask->height > 96 ||
        mask->alpha.size() != (size_t)mask->width * mask->height) return {};
    if (cacheBytes + mask->alpha.size() > 16 * 1024 * 1024 || cache.size() >= 1024) { cache.clear(); cacheBytes = 0; }
    cacheBytes += mask->alpha.size();
    cache.emplace(std::move(key), mask);
    return mask;
}
