#ifdef _WIN32
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

#include "PcGuiFont.h"
#include "PcGuiText.h"
#include "PcFont.h"
#include "Lang.h"

#include <algorithm>
#include <cstring>
#include <mutex>
#include <vector>

#ifndef _WIN32
const uint8_t* PcBakedGuiFont(int style);
#endif


namespace
{

    // глиф: маска 24x24, отступ рисования -4 по x, ширина шага
    struct Glyph
    {
        uint8_t alpha[24 * 24];
        int advance;
    };

    struct Atlas
    {
        bool ready = false;
        Glyph glyphs[128];
    };

    Atlas atlases[4];

    std::once_flag once[4];


    void Build(Atlas& atlas, PcGuiFont::Style style)
    {
#ifdef _WIN32
        int size = 13;
        int weight = FW_NORMAL;
        const wchar_t* face = L"Segoe UI";

        switch (style)
        {
        case PcGuiFont::Style::Bold: weight = FW_SEMIBOLD; break;
        case PcGuiFont::Style::Mono: face = L"Consolas"; size = 14; break;
        case PcGuiFont::Style::Title: weight = FW_SEMIBOLD; size = 15; break;
        default: break;
        }

        BITMAPINFO info{};

        info.bmiHeader.biSize = sizeof(info.bmiHeader);
        info.bmiHeader.biWidth = 24;
        info.bmiHeader.biHeight = -24;
        info.bmiHeader.biPlanes = 1;
        info.bmiHeader.biBitCount = 32;

        void* bits = nullptr;

        HDC dc = CreateCompatibleDC(nullptr);
        HBITMAP bmp = dc ? CreateDIBSection(dc, &info, DIB_RGB_COLORS, &bits, nullptr, 0) : nullptr;

        if (!bmp || !bits)
        {
            if (dc) DeleteDC(dc);
            return;
        }

        HFONT font = CreateFontW(-size, 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_TT_PRECIS,
            CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, (style == PcGuiFont::Style::Mono ? FIXED_PITCH : VARIABLE_PITCH) | FF_SWISS, face);

        HGDIOBJ oldBmp = SelectObject(dc, bmp);
        HGDIOBJ oldFont = SelectObject(dc, font);

        SetBkColor(dc, RGB(0, 0, 0));
        SetTextColor(dc, RGB(255, 255, 255));
        SetBkMode(dc, OPAQUE);

        for (int c = 32; c < 127; c++)
        {
            std::memset(bits, 0, 24 * 24 * 4);

            wchar_t ch = (wchar_t)c;

            // строка 16 точек: шрифт по центру высоты
            TextOutW(dc, 4, style == PcGuiFont::Style::Title ? 0 : 1, &ch, 1);

            SIZE extent{};

            GetTextExtentPoint32W(dc, &ch, 1, &extent);

            Glyph& g = atlas.glyphs[c];

            g.advance = style == PcGuiFont::Style::Mono ? 8 : (int)extent.cx;

            const uint32_t* px = (const uint32_t*)bits;

            for (int i = 0; i < 24 * 24; i++)
            {
                g.alpha[i] = (uint8_t)(px[i] & 0xFF);
            }
        }

        SelectObject(dc, oldFont);
        SelectObject(dc, oldBmp);
        DeleteObject(font);
        DeleteObject(bmp);
        DeleteDC(dc);

        atlas.ready = true;
#else
        // без GDI: глифы, заранее снятые со шрифтов Windows (--bake-fonts), иначе растровый 8x16
        if (const uint8_t* baked = PcBakedGuiFont((int)style))
        {
            for (int c = 32; c < 127; c++)
            {
                const uint8_t* src = baked + (c - 32) * (1 + 24 * 24);

                atlas.glyphs[c].advance = src[0];
                std::memcpy(atlas.glyphs[c].alpha, src + 1, 24 * 24);
            }

            atlas.ready = true;
        }
#endif
    }


    Atlas& Get(PcGuiFont::Style style)
    {
        int i = (int)style;

        std::call_once(once[i], [&] { Build(atlases[i], style); });

        return atlases[i];
    }


    uint32_t Mix(uint32_t a, uint32_t b, int alpha)
    {
        int r = (((a >> 16) & 0xFF) * (255 - alpha) + ((b >> 16) & 0xFF) * alpha) / 255;
        int g = (((a >> 8) & 0xFF) * (255 - alpha) + ((b >> 8) & 0xFF) * alpha) / 255;
        int bl = ((a & 0xFF) * (255 - alpha) + (b & 0xFF) * alpha) / 255;

        return (uint32_t)((r << 16) | (g << 8) | bl);
    }

}



std::vector<uint8_t> PcGuiFont::Export(Style style)
{
    Atlas& atlas = Get(style);
    std::vector<uint8_t> out;

    for (int c = 32; c < 127 && atlas.ready; c++)
    {
        out.push_back((uint8_t)atlas.glyphs[c].advance);
        out.insert(out.end(), atlas.glyphs[c].alpha, atlas.glyphs[c].alpha + 24 * 24);
    }

    return out;
}


// строка интерфейса на выбранном языке: перевод целиком из таблицы, буквы — в кодах шрифта экрана
bool& PcGuiFont::Plain()
{
    static thread_local bool plain = false;

    return plain;
}


static std::string Shown(const std::string& text)
{
    if (PcGuiFont::Plain())
    {
        return text;
    }

    std::string translated = Lang::TrText(text);

    return translated == text ? text : Lang::ToScreen(translated);
}


int PcGuiFont::Width(const std::string& source, Style style)
{
    if (auto mask = PcGuiText::Get(source, style))
    {
        if (style != Style::Mono) return mask->advance;
        std::string text = PcGuiText::Utf8(source);
        return 8 * (int)std::count_if(text.begin(), text.end(), [](char c) { return ((uint8_t)c & 0xC0) != 0x80; });
    }
    Atlas& atlas = Get(style);
    std::string text = Shown(source);

    int w = 0;

    for (char ch : text)
    {
        uint8_t c = (uint8_t)ch;

        w += (atlas.ready && c >= 32 && c < 127) ? atlas.glyphs[c].advance : 8;
    }

    return w;
}


int PcGuiFont::Draw(uint32_t* fb, int pitch, int clipW, int clipH, int x, int y, const std::string& source, uint32_t color, Style style)
{
    return DrawClipped(fb, pitch, clipW, clipH, 0, 0, clipW, clipH, x, y, source, color, style);
}


int PcGuiFont::DrawClipped(uint32_t* fb, int pitch, int clipW, int clipH, int clipX, int clipY, int clipRectW, int clipRectH,
    int x, int y, const std::string& source, uint32_t color, Style style)
{
    if (auto mask = PcGuiText::Get(source, style))
    {
        auto blit = [&](const PcGuiText::Mask& glyph, int origin)
        {
            for (int gy = 0; gy < glyph.height; gy++)
            {
                int py = y + gy;
                if (py < std::max(0, clipY) || py >= std::min(clipH, clipY + clipRectH)) continue;
                for (int gx = 0; gx < glyph.width; gx++)
                {
                    int px = origin + gx - 4;
                    if (px < std::max(0, clipX) || px >= std::min(clipW, clipX + clipRectW)) continue;
                    int alpha = glyph.alpha[(size_t)gy * glyph.width + gx];
                    if (alpha) { auto& pixel = fb[(size_t)py * pitch + px]; pixel = Mix(pixel, color, alpha); }
                }
            }
        };
        if (style != Style::Mono) { blit(*mask, x); return mask->advance; }
        // Сетка блокнота и консоли остаётся 8 пикселей; сглаживаются сами буквы.
        std::string text = PcGuiText::Utf8(source);
        PcGuiText::Utf8Scope plain;
        int cells = 0;
        for (size_t i = 0; i < text.size();)
        {
            size_t start = i++;
            while (i < text.size() && ((uint8_t)text[i] & 0xC0) == 0x80) i++;
            if (auto glyph = PcGuiText::Get(text.substr(start, i - start), style)) blit(*glyph, x + cells * 8);
            cells++;
        }
        return cells * 8;
    }
    Atlas& atlas = Get(style);
    std::string text = Shown(source);

    const uint8_t* bitmap = Lang::ScreenFont(16);

    int start = x;

    for (char ch : text)
    {
        uint8_t c = (uint8_t)ch;

        if (atlas.ready && c >= 32 && c < 127)
        {
            const Glyph& g = atlas.glyphs[c];

            for (int gy = 0; gy < 24; gy++)
            {
                int py = y + gy - (style == Style::Title ? 0 : 1) + (style == Style::Title ? 0 : 1);

                if (py < std::max(0, clipY) || py >= std::min(clipH, clipY + clipRectH))
                {
                    continue;
                }

                for (int gx = 0; gx < 24; gx++)
                {
                    int a = g.alpha[gy * 24 + gx];
                    int px = x + gx - 4;

                    if (a && px >= std::max(0, clipX) && px < std::min(clipW, clipX + clipRectW))
                    {
                        uint32_t& p = fb[(size_t)py * pitch + px];

                        p = Mix(p, color, a);
                    }
                }
            }

            x += g.advance;
            continue;
        }

        // растровый символ 8x16 (значки CP437)
        const uint8_t* glyph = bitmap + c * 16;

        for (int row = 0; row < 16; row++)
        {
            int py = y + row;

            if (py < std::max(0, clipY) || py >= std::min(clipH, clipY + clipRectH))
            {
                continue;
            }

            for (int col = 0; col < 8; col++)
            {
                int px = x + col;

                if ((glyph[row] & (0x80 >> col)) && px >= std::max(0, clipX) && px < std::min(clipW, clipX + clipRectW))
                {
                    fb[(size_t)py * pitch + px] = color;
                }
            }
        }

        x += 8;
    }

    return x - start;
}
