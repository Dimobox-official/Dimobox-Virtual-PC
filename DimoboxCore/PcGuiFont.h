#pragma once

#include <cstdint>
#include <string>
#include <vector>


// Шрифты графической оболочки Dimobox Core: сглаженные TrueType (Segoe UI, Consolas)
// через GDI Windows; без GDI — растровый шрифт 8x16 BIOS. Символы CP437 ниже 32 и выше 126
// (значки, рамки) всегда берутся из растрового шрифта.
namespace PcGuiFont
{

    enum class Style { Ui, Bold, Mono, Title };

    // рисует строку в буфер 32 бит (pitch — точек в строке); возвращает ширину
    int Draw(uint32_t* fb, int pitch, int clipW, int clipH, int x, int y, const std::string& text, uint32_t color, Style style);

    // рисует строку, ограничивая её прямоугольником clipX/Y/W/H внутри буфера
    int DrawClipped(uint32_t* fb, int pitch, int clipW, int clipH, int clipX, int clipY, int clipRectW, int clipRectH,
        int x, int y, const std::string& text, uint32_t color, Style style);

    int Width(const std::string& text, Style style);

    // true — строки рисуются как есть, без перевода (текст страниц браузера уже в кодах шрифта)
    bool& Plain();

    struct PlainScope
    {
        bool old;
        PlainScope() : old(Plain()) { Plain() = true; }
        ~PlainScope() { Plain() = old; }
    };

    // глифы 32..126 стиля: [шаг, маска 24x24] — для переноса шрифта на Android (--bake-fonts)
    std::vector<uint8_t> Export(Style style);

}
