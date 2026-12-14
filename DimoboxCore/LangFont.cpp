#ifdef _WIN32
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

#include "Lang.h"
#include "PcFont.h"

#include <cstring>
#include <mutex>
#include <vector>

#ifndef _WIN32
void PcBakedScreenFont(std::vector<uint8_t>& font, int height);
#endif


// Шрифт экрана Dimobox (BIOS, Dimobox Core): CP437, а для русского и украинского в клетки 80h..AFh и E0h..F9h
// рисуются буквы кириллицы шрифтом Windows (моноширинный, без сглаживания). Рамки 0B0h..0DFh не меняются.

namespace
{
    std::mutex fontLock;
    std::vector<uint8_t> fonts[3];      // 8, 14, 16 строк

    // буква кириллицы для клетки шрифта (как в Lang::ToScreen); 0 — клетка не меняется
    wchar_t CellChar(int code)
    {
        if (code >= 0x80 && code <= 0x9F) return (wchar_t)(0x410 + code - 0x80);
        if (code >= 0xA0 && code <= 0xAF) return (wchar_t)(0x430 + code - 0xA0);
        if (code >= 0xE0 && code <= 0xEF) return (wchar_t)(0x440 + code - 0xE0);

        static const wchar_t extra[10] = { 0x401, 0x451, 0x404, 0x454, 0x407, 0x457, 0x406, 0x456, 0x490, 0x491 };

        if (code >= 0xF0 && code <= 0xF9)
        {
            return extra[code - 0xF0];
        }

        return 0;
    }

    // глифы height x 8 из шрифта Windows: рисуем в 1-битный DIB и берём по 8 точек на строку
    void Rasterize(std::vector<uint8_t>& font, int height)
    {
#ifdef _WIN32
        HDC dc = CreateCompatibleDC(nullptr);

        struct
        {
            BITMAPINFOHEADER h;
            RGBQUAD colors[2];
        } info = {};

        info.h.biSize = sizeof(BITMAPINFOHEADER);
        info.h.biWidth = 32;
        info.h.biHeight = -height;
        info.h.biPlanes = 1;
        info.h.biBitCount = 1;
        info.colors[1] = { 255, 255, 255, 0 };

        void* bits = nullptr;
        HBITMAP bitmap = CreateDIBSection(dc, (BITMAPINFO*)&info, DIB_RGB_COLORS, &bits, nullptr, 0);
        HGDIOBJ oldBitmap = SelectObject(dc, bitmap);

        // высота букв чуть меньше клетки: сверху и снизу остаётся место, как у шрифтов VGA
        HFONT gdiFont = CreateFontW(height, 8, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
            RUSSIAN_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, NONANTIALIASED_QUALITY, FIXED_PITCH | FF_MODERN, L"Consolas");
        HGDIOBJ oldFont = SelectObject(dc, gdiFont);

        SetTextColor(dc, RGB(255, 255, 255));
        SetBkColor(dc, RGB(0, 0, 0));
        SetBkMode(dc, OPAQUE);

        for (int code = 0x80; code < 0x100; code++)
        {
            wchar_t c = CellChar(code);

            if (!c)
            {
                continue;
            }

            RECT r = { 0, 0, 32, height };

            FillRect(dc, &r, (HBRUSH)GetStockObject(BLACK_BRUSH));
            TextOutW(dc, 0, 0, &c, 1);
            GdiFlush();

            const uint8_t* row = static_cast<const uint8_t*>(bits);
            int stride = 4;     // 32 точки на строку = 4 байта

            for (int y = 0; y < height; y++)
            {
                font[(size_t)code * height + y] = row[y * stride];
            }
        }

        SelectObject(dc, oldFont);
        DeleteObject(gdiFont);
        SelectObject(dc, oldBitmap);
        DeleteObject(bitmap);
        DeleteDC(dc);
#else
        PcBakedScreenFont(font, height);
#endif
    }
}


namespace Lang
{
    const uint8_t* ScreenFont(int height)
    {
        if (!NeedsCyrillic() || (height != 8 && height != 14 && height != 16))
        {
            return PcFont(height);
        }

        std::lock_guard<std::mutex> lock(fontLock);

        std::vector<uint8_t>& font = fonts[height == 8 ? 0 : (height == 14 ? 1 : 2)];

        if (font.empty())
        {
            font.assign(PcFont(height), PcFont(height) + 256 * height);
            Rasterize(font, height);
        }

        return font.data();
    }
}
