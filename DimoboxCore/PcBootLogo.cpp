#ifdef _WIN32
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

#include "PcBootLogo.h"
#include "PcMachine.h"
#include "PcFont.h"
#include "PcEmblem.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <vector>
#include <cwchar>

#ifndef _WIN32
// AndroidCompat.cpp: маски текста заставки, снятые с Windows (--bake-fonts)
const uint8_t* PcBakedLogoText(size_t& size);
#endif


// Заставка загрузки PC-машины (как у VirtualBox и VMware): VESA 640x480, 32 бита.
// Фон — градиент, по центру объёмный куб-логотип и надпись «Dimobox» сглаженным шрифтом,
// ниже полоса загрузки и подсказки клавиш. Своя картинка: BMP 24/32 бита (logoImage в vm.cfg
// или logo.bmp в папке ВМ) — рисуется по центру вместо куба и надписи.


namespace
{

    // размер текущего кадра: заставка 640x480 или обои рабочего стола
    int W = PcBootLogo::Width;
    int H = PcBootLogo::Height;

    uint32_t* Frame(PcMachine& m)
    {
        return (uint32_t*)m.vram.data();
    }


    uint32_t Mix(uint32_t a, uint32_t b, double t)
    {
        t = std::clamp(t, 0.0, 1.0);

        int r = (int)(((a >> 16) & 0xFF) * (1 - t) + ((b >> 16) & 0xFF) * t);
        int g = (int)(((a >> 8) & 0xFF) * (1 - t) + ((b >> 8) & 0xFF) * t);
        int bl = (int)((a & 0xFF) * (1 - t) + (b & 0xFF) * t);

        return (uint32_t)((r << 16) | (g << 8) | bl);
    }


    void Blend(uint32_t* fb, int x, int y, uint32_t color, double alpha)
    {
        if (x < 0 || y < 0 || x >= W || y >= H || alpha <= 0)
        {
            return;
        }

        uint32_t& p = fb[y * W + x];

        p = Mix(p, color, alpha);
    }


    // фон: тёмно-синий сверху, почти чёрный снизу, мягкое пятно света за логотипом
    void Background(uint32_t* fb)
    {
        for (int y = 0; y < H; y++)
        {
            for (int x = 0; x < W; x++)
            {
                double t = (double)y / H;

                uint32_t c = Mix(0x0B1E3F, 0x02060E, t);

                double dx = (x - W / 2) / 260.0;
                double dy = (y - 190) / 170.0;
                double glow = std::exp(-(dx * dx + dy * dy) * 1.6);

                fb[y * W + x] = Mix(c, 0x2468B8, glow * 0.45);
            }
        }
    }


    // заливка многоугольника с градиентом по вертикали и сглаживанием (4x4 выборки)
    void Polygon(uint32_t* fb, const std::vector<std::pair<double, double>>& p, uint32_t top, uint32_t bottom)
    {
        double minY = 1e9, maxY = -1e9, minX = 1e9, maxX = -1e9;

        for (auto& v : p)
        {
            minY = std::min(minY, v.second);
            maxY = std::max(maxY, v.second);
            minX = std::min(minX, v.first);
            maxX = std::max(maxX, v.first);
        }

        auto inside = [&](double x, double y)
        {
            bool in = false;

            for (size_t i = 0, j = p.size() - 1; i < p.size(); j = i++)
            {
                if (((p[i].second > y) != (p[j].second > y)) &&
                    (x < (p[j].first - p[i].first) * (y - p[i].second) / (p[j].second - p[i].second) + p[i].first))
                {
                    in = !in;
                }
            }

            return in;
        };

        for (int y = (int)minY; y <= (int)maxY + 1; y++)
        {
            for (int x = (int)minX; x <= (int)maxX + 1; x++)
            {
                int hits = 0;

                for (int sy = 0; sy < 4; sy++)
                {
                    for (int sx = 0; sx < 4; sx++)
                    {
                        hits += inside(x + (sx + 0.5) / 4, y + (sy + 0.5) / 4) ? 1 : 0;
                    }
                }

                if (hits)
                {
                    double t = (y - minY) / std::max(1.0, maxY - minY);

                    Blend(fb, x, y, Mix(top, bottom, t), hits / 16.0);
                }
            }
        }
    }


    // объёмный куб: верх, левая и правая грани
    void Cube(uint32_t* fb, double cx, double cy, double s)
    {
        double h = s * 0.5;

        std::pair<double, double> topP = { cx, cy - s }, left = { cx - s * 0.87, cy - h }, right = { cx + s * 0.87, cy - h };
        std::pair<double, double> center = { cx, cy }, bl = { cx - s * 0.87, cy + h }, br = { cx + s * 0.87, cy + h };
        std::pair<double, double> bottom = { cx, cy + s };

        Polygon(fb, { topP, right, center, left }, 0x9FE7FF, 0x4FB4F0);
        Polygon(fb, { left, center, bottom, bl }, 0x2F7FE0, 0x1846A0);
        Polygon(fb, { center, right, br, bottom }, 0x6A3FD0, 0x3A1E8A);

        // светлые рёбра
        for (int i = 0; i <= 200; i++)
        {
            double t = i / 200.0;

            Blend(fb, (int)(center.first), (int)(center.second + (bottom.second - center.second) * t), 0xFFFFFF, 0.35);
            Blend(fb, (int)(center.first + (left.first - center.first) * t), (int)(center.second + (left.second - center.second) * t), 0xFFFFFF, 0.35);
            Blend(fb, (int)(center.first + (right.first - center.first) * t), (int)(center.second + (right.second - center.second) * t), 0xFFFFFF, 0.35);
        }
    }


    // текст шрифтом 8x16, увеличенным в scale раз, со сглаживанием краёв
    void Text(uint32_t* fb, int x, int y, const std::string& text, int scale, uint32_t top, uint32_t bottom, bool shadow)
    {
        const uint8_t* font = PcFont(16);

        int w = (int)text.size() * 8 * scale;
        int h = 16 * scale;

        auto bit = [&](int ch, int gx, int gy)
        {
            if (gx < 0 || gx >= 8 || gy < 0 || gy >= 16)
            {
                return 0.0;
            }

            return (font[ch * 16 + gy] & (0x80 >> gx)) ? 1.0 : 0.0;
        };

        std::vector<double> mask((size_t)w * h, 0.0);

        for (int py = 0; py < h; py++)
        {
            for (int px = 0; px < w; px++)
            {
                int index = px / (8 * scale);
                int ch = (uint8_t)text[(size_t)index];

                // 3x3 выборки на пиксель по билинейно размытой маске
                double sum = 0;

                for (int sy = 0; sy < 3; sy++)
                {
                    for (int sx = 0; sx < 3; sx++)
                    {
                        double fx = ((px % (8 * scale)) + (sx + 0.5) / 3.0) / scale - 0.5;
                        double fy = (py + (sy + 0.5) / 3.0) / scale - 0.5;

                        int ix = (int)std::floor(fx), iy = (int)std::floor(fy);
                        double ax = fx - ix, ay = fy - iy;

                        double v = bit(ch, ix, iy) * (1 - ax) * (1 - ay) + bit(ch, ix + 1, iy) * ax * (1 - ay) +
                            bit(ch, ix, iy + 1) * (1 - ax) * ay + bit(ch, ix + 1, iy + 1) * ax * ay;

                        sum += v;
                    }
                }

                double a = sum / 9.0;

                // сглаженный, но чёткий край
                mask[(size_t)py * w + px] = std::clamp((a - 0.25) * 2.0, 0.0, 1.0);
            }
        }

        if (shadow)
        {
            for (int py = 0; py < h; py++)
            {
                for (int px = 0; px < w; px++)
                {
                    Blend(fb, x + px + scale / 2 + 1, y + py + scale / 2 + 1, 0x000000, mask[(size_t)py * w + px] * 0.55);
                }
            }
        }

        for (int py = 0; py < h; py++)
        {
            uint32_t c = Mix(top, bottom, (double)py / h);

            for (int px = 0; px < w; px++)
            {
                Blend(fb, x + px, y + py, c, mask[(size_t)py * w + px]);
            }
        }
    }


    void Centered(uint32_t* fb, int y, const std::string& text, int scale, uint32_t top, uint32_t bottom, bool shadow)
    {
        Text(fb, (W - (int)text.size() * 8 * scale) / 2, y, text, scale, top, bottom, shadow);
    }


    // маска сглаженного текста: строки альфы w x h, левый верхний угол (x0, y0) относительно точки вывода
    struct TextMask
    {
        int adv = 0, x0 = 0, y0 = 0, w = 0, h = 0;
        std::vector<uint8_t> a;
    };

    // тексты заставки, «запекаемые» для сборок без GDI (Android): целые строки и глифы мелкого шрифта
    struct LogoText { const wchar_t* text; int size, weight, spacing; };

    const LogoText LogoTexts[] =
    {
        { L"Dimobox", 76, 600, 0 },
        { L"VIRTUAL  PC   2.0", 15, 400, 6 },
        { L"DEL  Setup        F1  Dimobox Core        F2  File Manager        Enter  Boot", 14, 400, 0 },
        { L"Dimobox PC BIOS 2.0", 13, 400, 0 },
    };

    // глифы для строк, которые меняются (память, устройства): размер 13, символы 32..126 и «·»
    const int GlyphSize = 13;

#ifdef _WIN32
    // GDI: текст по центру полосы шириной W (center) или от левого края, обрезка до рамки
    bool GdiMask(const wchar_t* text, int size, int weight, int spacing, bool center, TextMask& m)
    {
        const int bw = W, bh = size * 2;
        BITMAPINFO info{};

        info.bmiHeader.biSize = sizeof(info.bmiHeader);
        info.bmiHeader.biWidth = bw;
        info.bmiHeader.biHeight = -bh;
        info.bmiHeader.biPlanes = 1;
        info.bmiHeader.biBitCount = 32;

        void* bits = nullptr;
        HDC dc = CreateCompatibleDC(nullptr);
        HBITMAP bmp = CreateDIBSection(dc, &info, DIB_RGB_COLORS, &bits, nullptr, 0);

        if (!dc || !bmp || !bits)
        {
            if (bmp) DeleteObject(bmp);
            if (dc) DeleteDC(dc);
            return false;
        }

        HGDIOBJ oldBmp = SelectObject(dc, bmp);
        HFONT font = CreateFontW(-size, 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_TT_PRECIS,
            CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, VARIABLE_PITCH | FF_SWISS, L"Segoe UI");
        HGDIOBJ oldFont = SelectObject(dc, font);

        SetTextCharacterExtra(dc, spacing);
        SetBkColor(dc, RGB(0, 0, 0));
        SetTextColor(dc, RGB(255, 255, 255));

        RECT r{ 0, 0, bw, bh };
        SIZE extent{};

        std::memset(bits, 0, (size_t)bw * bh * 4);
        DrawTextW(dc, text, -1, &r, (center ? DT_CENTER : DT_LEFT) | DT_TOP | DT_SINGLELINE | DT_NOPREFIX);
        GetTextExtentPoint32W(dc, text, (int)wcslen(text), &extent);

        const uint32_t* px = (const uint32_t*)bits;
        int left = bw, right = -1, top = bh, bottom = -1;

        for (int yy = 0; yy < bh; yy++)
        {
            for (int x = 0; x < bw; x++)
            {
                if (px[yy * bw + x] & 0xFF)
                {
                    left = std::min(left, x); right = std::max(right, x);
                    top = std::min(top, yy); bottom = std::max(bottom, yy);
                }
            }
        }

        m = TextMask();
        m.adv = extent.cx;

        if (right >= 0)
        {
            m.x0 = left - (center ? bw / 2 : 0);
            m.y0 = top;
            m.w = right - left + 1;
            m.h = bottom - top + 1;
            m.a.resize((size_t)m.w * m.h);

            for (int yy = 0; yy < m.h; yy++)
            {
                for (int x = 0; x < m.w; x++)
                {
                    m.a[(size_t)yy * m.w + x] = (uint8_t)(px[(top + yy) * bw + left + x] & 0xFF);
                }
            }
        }

        SelectObject(dc, oldFont);
        SelectObject(dc, oldBmp);
        DeleteObject(font);
        DeleteObject(bmp);
        DeleteDC(dc);
        return true;
    }
#else
    // запечённые маски (BakedFonts.h): записи [adv x0 y0 w h (int16)] + w*h байт — сначала LogoTexts, потом глифы
    std::vector<TextMask>& Baked()
    {
        static std::vector<TextMask> masks = []()
        {
            std::vector<TextMask> out;
            size_t n = 0;
            const uint8_t* p = PcBakedLogoText(n);
            const uint8_t* end = p ? p + n : p;

            while (p && p + 10 <= end)
            {
                TextMask m;
                int16_t v[5];
                std::memcpy(v, p, 10);
                p += 10;
                m.adv = v[0]; m.x0 = v[1]; m.y0 = v[2]; m.w = v[3]; m.h = v[4];

                if (p + (size_t)m.w * m.h > end) break;

                m.a.assign(p, p + (size_t)m.w * m.h);
                p += (size_t)m.w * m.h;
                out.push_back(std::move(m));
            }

            return out;
        }();

        return masks;
    }
#endif

    const int LogoTextCount = (int)(sizeof(LogoTexts) / sizeof(LogoTexts[0]));

    // номер глифа: 32..126 -> 0..94, «·» -> 95
    int GlyphIndex(wchar_t c) { return c >= 32 && c <= 126 ? c - 32 : (c == 0xB7 ? 95 : -1); }

    void BlitMask(uint32_t* fb, int x, int y, const TextMask& m, int size, uint32_t top, uint32_t bottom, bool shadow)
    {
        if (shadow)
        {
            for (int yy = 0; yy < m.h; yy++)
                for (int xx = 0; xx < m.w; xx++)
                    Blend(fb, x + m.x0 + xx + 2, y + m.y0 + yy + 3, 0x000000, m.a[(size_t)yy * m.w + xx] / 255.0 * 0.5);
        }

        for (int yy = 0; yy < m.h; yy++)
        {
            uint32_t c = Mix(top, bottom, (double)(m.y0 + yy) / (size * 1.3));

            for (int xx = 0; xx < m.w; xx++)
            {
                Blend(fb, x + m.x0 + xx, y + m.y0 + yy, c, m.a[(size_t)yy * m.w + xx] / 255.0);
            }
        }
    }


    // сглаженный текст шрифтом TrueType: Windows — GDI, Android — запечённые маски (строка целиком или по глифам)
    bool TrueType(uint32_t* fb, int cx, int y, const wchar_t* text, int size, int weight, uint32_t top, uint32_t bottom,
        bool shadow, int spacing = 0)
    {
#ifdef _WIN32
        TextMask m;

        if (!GdiMask(text, size, weight, spacing, true, m))
        {
            return false;
        }

        BlitMask(fb, cx, y, m, size, top, bottom, shadow);
        return true;
#else
        std::vector<TextMask>& baked = Baked();

        for (int i = 0; i < LogoTextCount && i < (int)baked.size(); i++)
        {
            if (LogoTexts[i].size == size && std::wcscmp(LogoTexts[i].text, text) == 0)
            {
                BlitMask(fb, cx, y, baked[i], size, top, bottom, shadow);
                return true;
            }
        }

        if (size != GlyphSize || (int)baked.size() < LogoTextCount + 96 || weight > 500 || spacing)
        {
            return false;
        }

        int total = 0;

        for (const wchar_t* p = text; *p; p++)
        {
            int g = GlyphIndex(*p);
            if (g < 0) return false;
            total += baked[LogoTextCount + g].adv;
        }

        int x = cx - total / 2;

        for (const wchar_t* p = text; *p; p++)
        {
            const TextMask& m = baked[LogoTextCount + GlyphIndex(*p)];
            BlitMask(fb, x, y, m, size, top, bottom, shadow);
            x += m.adv;
        }

        return true;
#endif
    }


    // картинка пользователя: BMP 24/32 бита без сжатия
    bool UserImage(uint32_t* fb, const std::string& path)
    {
        std::filesystem::path p(std::u8string(reinterpret_cast<const char8_t*>(path.data()), path.size()));

        std::ifstream in(p, std::ios::binary);

        if (!in)
        {
            return false;
        }

        std::vector<uint8_t> data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());

        if (data.size() < 54 || data[0] != 'B' || data[1] != 'M')
        {
            return false;
        }

        auto u32 = [&](size_t at) { uint32_t v; std::memcpy(&v, &data[at], 4); return v; };
        auto u16 = [&](size_t at) { return (uint16_t)(data[at] | (data[at + 1] << 8)); };

        uint32_t offset = u32(10);
        int32_t bw = (int32_t)u32(18);
        int32_t bh = (int32_t)u32(22);
        int bits = u16(28);
        uint32_t compression = u32(30);

        bool topDown = bh < 0;

        bh = std::abs(bh);

        if ((bits != 24 && bits != 32) || (compression != 0 && compression != 3) || bw <= 0 || bh <= 0 || bw > 8192 || bh > 8192)
        {
            return false;
        }

        size_t stride = ((size_t)bw * (bits / 8) + 3) & ~(size_t)3;

        if (offset + stride * bh > data.size())
        {
            return false;
        }

        // вписать в 600x380 без растяжения
        double scale = std::min({ 1.0 * 600 / bw, 1.0 * 380 / bh, 1.0 });

        int dw = std::max(1, (int)(bw * scale));
        int dh = std::max(1, (int)(bh * scale));
        int x0 = (W - dw) / 2;
        int y0 = (400 - dh) / 2;

        for (int y = 0; y < dh; y++)
        {
            int sy = std::min(bh - 1, (int)(y / scale));
            int row = topDown ? sy : bh - 1 - sy;

            const uint8_t* line = &data[offset + stride * row];

            for (int x = 0; x < dw; x++)
            {
                int sx = std::min(bw - 1, (int)(x / scale));
                const uint8_t* px = line + (size_t)sx * (bits / 8);

                fb[(y0 + y) * W + x0 + x] = ((uint32_t)px[2] << 16) | ((uint32_t)px[1] << 8) | px[0];
            }
        }

        return true;
    }

}



void PcBootLogo::Wallpaper(uint32_t* fb, int width, int height)
{
    W = width;
    H = height;

    for (int y = 0; y < H; y++)
    {
        for (int x = 0; x < W; x++)
        {
            double t = (double)y / H;

            uint32_t c = Mix(0x1A3F78, 0x081428, t);

            double dx = (x - W * 0.5) / (W * 0.45);
            double dy = (y - H * 0.42) / (H * 0.45);
            double glow = std::exp(-(dx * dx + dy * dy) * 1.4);

            fb[y * W + x] = Mix(c, 0x3A86D8, glow * 0.5);
        }
    }

    // всегда по центру и в пропорции при любом разрешении (и широком, и 4:3)
    double s = std::min((double)H, W * 0.75) / 8.0;

    PcEmblem::Draw(fb, W, H, W * 0.5, H * 0.36, s);

    TrueType(fb, (int)(W * 0.5), (int)(H * 0.36 + s * 1.25), L"Dimobox", (int)(s * 0.95), FW_SEMIBOLD, 0xFFFFFF, 0xB8D8FF, true);

    W = PcBootLogo::Width;
    H = PcBootLogo::Height;
}


void PcBootLogo::Draw(PcMachine& m, const std::string& imagePath)
{
    uint32_t* fb = Frame(m);

    W = PcBootLogo::Width;
    H = PcBootLogo::Height;

    PcEmblem::Background(fb, W, H, W / 2.0, 150);

    bool custom = false;

    if (!imagePath.empty())
    {
        custom = UserImage(fb, imagePath);
    }

    if (!custom)
    {
        PcEmblem::Draw(fb, W, H, W / 2.0, 138, 76);

        if (!TrueType(fb, W / 2, 238, L"Dimobox", 76, FW_SEMIBOLD, 0xFFFFFF, 0xC8DCFF, true))
        {
            Centered(fb, 244, "Dimobox", 5, 0xFFFFFF, 0xC8DCFF, true);
        }

        if (!TrueType(fb, W / 2, 334, L"VIRTUAL  PC   2.0", 15, FW_NORMAL, 0x8FB8E8, 0x8FB8E8, false, 6))
        {
            Centered(fb, 342, "V I R T U A L   P C   2 . 0", 1, 0x8FB8E8, 0x8FB8E8, false);
        }
    }

    // рамка полосы загрузки
    for (int x = BarX - 2; x < BarX + BarWidth + 2; x++)
    {
        Blend(fb, x, BarY - 2, 0x5A7CA8, 0.8);
        Blend(fb, x, BarY + BarHeight + 1, 0x5A7CA8, 0.8);
    }

    for (int y = BarY - 2; y < BarY + BarHeight + 2; y++)
    {
        Blend(fb, BarX - 2, y, 0x5A7CA8, 0.8);
        Blend(fb, BarX + BarWidth + 1, y, 0x5A7CA8, 0.8);
    }

    for (int y = BarY; y < BarY + BarHeight; y++)
    {
        for (int x = BarX; x < BarX + BarWidth; x++)
        {
            fb[y * W + x] = 0x0A1424;
        }
    }

    if (!TrueType(fb, W / 2, 414, L"DEL  Setup        F1  Dimobox Core        F2  File Manager        Enter  Boot", 14, FW_NORMAL,
        0xD0DEF2, 0xD0DEF2, false))
    {
        Centered(fb, 420, "DEL  Setup     F1  Dimobox Core     F2  File Manager     Enter  Boot", 1, 0xC8D8EE, 0xC8D8EE, false);
    }

    char about[96];

    std::snprintf(about, sizeof(about), "%u MB RAM   \xB7   x86 P6   \xB7   VGA / VESA   \xB7   IDE   \xB7   PCI",
        (unsigned)(m.TotalRam() / (1024 * 1024)));

    std::wstring wabout(about, about + std::strlen(about));

    for (wchar_t& c : wabout)
    {
        c = (wchar_t)(uint8_t)c;
    }

    if (!TrueType(fb, W / 2, 446, wabout.c_str(), 13, FW_NORMAL, 0x6688B0, 0x6688B0, false))
    {
        Centered(fb, 448, about, 1, 0x5F7EA6, 0x5F7EA6, false);
    }

    if (!TrueType(fb, W - 90, 6, L"Dimobox PC BIOS 2.0", 13, FW_NORMAL, 0x4F6E98, 0x4F6E98, false))
    {
        Text(fb, W - 8 * 20 - 10, 4, "Dimobox PC BIOS 2.0", 1, 0x45628A, 0x45628A, false);
    }
}


void PcBootLogo::Progress(PcMachine& m, double fraction)
{
    uint32_t* fb = Frame(m);

    int filled = (int)(BarWidth * std::clamp(fraction, 0.0, 1.0));

    for (int y = BarY; y < BarY + BarHeight; y++)
    {
        double t = (double)(y - BarY) / BarHeight;

        for (int x = BarX; x < BarX + filled; x++)
        {
            // полоса с бликом сверху
            uint32_t c = Mix(0x7FD4FF, 0x2B7FE0, t);

            c = Mix(c, 0xB070FF, (double)(x - BarX) / BarWidth * 0.6);

            fb[y * W + x] = c;
        }
    }
}


std::vector<uint8_t> PcBootLogo::ExportTexts()
{
    std::vector<uint8_t> out;

#ifdef _WIN32
    auto put = [&](const TextMask& m)
    {
        int16_t v[5] = { (int16_t)m.adv, (int16_t)m.x0, (int16_t)m.y0, (int16_t)m.w, (int16_t)m.h };
        const uint8_t* b = (const uint8_t*)v;
        out.insert(out.end(), b, b + 10);
        out.insert(out.end(), m.a.begin(), m.a.end());
    };

    W = Width;

    for (const LogoText& t : LogoTexts)
    {
        TextMask m;
        GdiMask(t.text, t.size, t.weight, t.spacing, true, m);
        put(m);
    }

    for (int g = 0; g < 96; g++)
    {
        wchar_t s[2] = { (wchar_t)(g < 95 ? 32 + g : 0xB7), 0 };
        TextMask m;
        GdiMask(s, GlyphSize, 400, 0, false, m);
        put(m);
    }
#endif

    return out;
}
