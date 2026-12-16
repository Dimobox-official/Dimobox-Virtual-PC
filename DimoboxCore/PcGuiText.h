#pragma once
#include "PcGuiFont.h"
#include <functional>
#include <memory>

// Сглаженная строка Unicode с системным подбором шрифта и формированием текста.
namespace PcGuiText
{
    struct Mask
    {
        int width = 0, height = 0, advance = 0;
        std::vector<uint8_t> alpha;
    };
    using Renderer = std::function<bool(const std::string&, PcGuiFont::Style, int, Mask&)>;
    void SetRenderer(Renderer renderer);
    void SetFamily(int family);
    int Family();
    std::shared_ptr<const Mask> Get(const std::string& source, PcGuiFont::Style style);
    std::string Utf8(const std::string& source);
    bool& RawUtf8();
    struct Utf8Scope
    {
        bool old;
        Utf8Scope() : old(RawUtf8()) { RawUtf8() = true; }
        explicit Utf8Scope(bool on) : old(RawUtf8()) { if (on) RawUtf8() = true; }
        ~Utf8Scope() { RawUtf8() = old; }
    };
    bool RenderWindows(const std::string&, PcGuiFont::Style, int, Mask&);
}
