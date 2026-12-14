#include "PcEmblem.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <vector>


namespace
{
    struct P { double x, y; };

    struct Face
    {
        P v[4];
        int n;
        uint32_t top, bottom, rim;
    };

    double Channel(uint32_t c, int shift) { return ((c >> shift) & 0xFF) / 255.0; }

    // цвет с альфой поверх: dst = dst*(1-a) + src*a, а затем свечение складывается
    void Over(uint32_t& d, double r, double g, double b, double a)
    {
        double dr = Channel(d, 16), dg = Channel(d, 8), db = Channel(d, 0), da = ((d >> 24) & 0xFF) / 255.0;

        double oa = a + da * (1 - a);
        double k = oa > 0 ? 1 / oa : 0;

        dr = (r * a + dr * da * (1 - a)) * k;
        dg = (g * a + dg * da * (1 - a)) * k;
        db = (b * a + db * da * (1 - a)) * k;

        auto q = [](double v) { return (uint32_t)std::clamp((int)std::lround(v * 255), 0, 255); };

        d = (q(oa) << 24) | (q(dr) << 16) | (q(dg) << 8) | q(db);
    }

    bool Inside(const Face& f, double x, double y)
    {
        bool in = false;

        for (int i = 0, j = f.n - 1; i < f.n; j = i++)
        {
            if (((f.v[i].y > y) != (f.v[j].y > y)) &&
                (x < (f.v[j].x - f.v[i].x) * (y - f.v[i].y) / (f.v[j].y - f.v[i].y) + f.v[i].x))
            {
                in = !in;
            }
        }

        return in;
    }

    double SegmentDistance(P a, P b, double x, double y)
    {
        double dx = b.x - a.x, dy = b.y - a.y;
        double t = std::clamp(((x - a.x) * dx + (y - a.y) * dy) / std::max(1e-9, dx * dx + dy * dy), 0.0, 1.0);
        double px = a.x + dx * t - x, py = a.y + dy * t - y;

        return std::sqrt(px * px + py * py);
    }

    double EdgeDistance(const Face& f, double x, double y)
    {
        double d = 1e9;

        for (int i = 0, j = f.n - 1; i < f.n; j = i++)
        {
            d = std::min(d, SegmentDistance(f.v[j], f.v[i], x, y));
        }

        return d;
    }

    // панель, сжатая к своему центру (между панелями — тёмные зазоры)
    Face Inset(Face f, double amount)
    {
        double cx = 0, cy = 0;

        for (int i = 0; i < f.n; i++)
        {
            cx += f.v[i].x;
            cy += f.v[i].y;
        }

        cx /= f.n;
        cy /= f.n;

        for (int i = 0; i < f.n; i++)
        {
            double dx = f.v[i].x - cx, dy = f.v[i].y - cy;
            double len = std::sqrt(dx * dx + dy * dy);
            double k = std::max(0.0, (len - amount) / std::max(1e-9, len));

            f.v[i] = { cx + dx * k, cy + dy * k };
        }

        return f;
    }

    std::vector<Face> Faces(double cx, double cy, double s)
    {
        double w = s * 0.866, h = s * 0.5;

        P top = { cx, cy - s }, ul = { cx - w, cy - h }, ur = { cx + w, cy - h };
        P c = { cx, cy }, ll = { cx - w, cy + h }, lr = { cx + w, cy + h }, bottom = { cx, cy + s };

        std::vector<Face> f(4);

        f[0] = { { top, c, ul, ul }, 3, 0xFF8A2A, 0xFF3C1A, 0xFFC07A };       // верх слева: красно-оранжевая
        f[1] = { { top, ur, c, c }, 3, 0x8BEA5A, 0x22B04C, 0xC8FF9A };        // верх справа: зелёная
        f[2] = { { ul, c, bottom, ll }, 4, 0x5FC8FF, 0x1A5FE0, 0xA8E4FF };    // слева: синяя
        f[3] = { { c, ur, lr, bottom }, 4, 0xFFE45A, 0xF2A40E, 0xFFF4B0 };    // справа: жёлтая

        for (Face& x : f)
        {
            x = Inset(x, s * 0.045);
        }

        return f;
    }
}


void PcEmblem::Background(uint32_t* fb, int width, int height, double glowX, double glowY)
{
    for (int y = 0; y < height; y++)
    {
        for (int x = 0; x < width; x++)
        {
            double t = (double)y / std::max(1, height);
            double dx = (x - glowX) / (width * 0.55), dy = (y - glowY) / (height * 0.55);
            double g = std::exp(-(dx * dx + dy * dy) * 1.8);

            double r = 0.020 + 0.03 * (1 - t) + g * 0.10;
            double gg = 0.035 + 0.05 * (1 - t) + g * 0.17;
            double b = 0.085 + 0.10 * (1 - t) + g * 0.34;

            // лёгкая сетка точек, как на фото
            if ((x % 6 == 0) && (y % 6 == 0))
            {
                r += 0.012; gg += 0.016; b += 0.028;
            }

            auto q = [](double v) { return (uint32_t)std::clamp((int)std::lround(v * 255), 0, 255); };

            fb[(size_t)y * width + x] = 0xFF000000u | (q(r) << 16) | (q(gg) << 8) | q(b);
        }
    }
}


void PcEmblem::Draw(uint32_t* fb, int width, int height, double cx, double cy, double s, bool opaque)
{
    std::vector<Face> faces = Faces(cx, cy, s);

    // контур всего куба: в зазорах между панелями свечения почти нет — они остаются тёмными
    Face hull = { { { cx, cy - s }, { cx + s * 0.866, cy - s * 0.5 }, { cx + s * 0.866, cy + s * 0.5 }, { cx, cy + s } }, 4, 0, 0, 0 };
    Face hull2 = { { { cx, cy + s }, { cx - s * 0.866, cy + s * 0.5 }, { cx - s * 0.866, cy - s * 0.5 }, { cx, cy - s } }, 4, 0, 0, 0 };

    double glowR = s * 0.16;
    int x0 = std::max(0, (int)(cx - s * 1.9)), x1 = std::min(width - 1, (int)(cx + s * 1.9));
    int y0 = std::max(0, (int)(cy - s * 1.9)), y1 = std::min(height - 1, (int)(cy + s * 1.9));

    for (int y = y0; y <= y1; y++)
    {
        for (int x = x0; x <= x1; x++)
        {
            uint32_t& d = fb[(size_t)y * width + x];

            // 1) неоновое свечение снаружи панелей (складывается)
            double gr = 0, gg = 0, gb = 0;

            for (const Face& f : faces)
            {
                double dist = EdgeDistance(f, x + 0.5, y + 0.5);

                if (!Inside(f, x + 0.5, y + 0.5) && dist < glowR * 5)
                {
                    bool gap = Inside(hull, x + 0.5, y + 0.5) || Inside(hull2, x + 0.5, y + 0.5);
                    double a = std::exp(-dist / (gap ? glowR * 0.12 : glowR)) * (gap ? 0.25 : 0.55);

                    gr += Channel(f.top, 16) * a;
                    gg += Channel(f.top, 8) * a;
                    gb += Channel(f.top, 0) * a;
                }
            }

            if (gr + gg + gb > 0.002)
            {
                double dr = Channel(d, 16) + gr, dg = Channel(d, 8) + gg, db = Channel(d, 0) + gb;
                double da = opaque ? 1.0 : ((d >> 24) & 0xFF) / 255.0;
                double ga = std::min(1.0, std::max({ gr, gg, gb }));

                auto q = [](double v) { return (uint32_t)std::clamp((int)std::lround(v * 255), 0, 255); };

                if (da < 1)
                {
                    // прозрачный фон (иконки): свечение — полупрозрачный цвет
                    double a = std::max(da, ga);
                    double k = a > 0 ? 1 / a : 0;

                    d = (q(a) << 24) | (q(std::min(1.0, (Channel(d, 16) * da + gr) * k)) << 16) |
                        (q(std::min(1.0, (Channel(d, 8) * da + gg) * k)) << 8) | q(std::min(1.0, (Channel(d, 0) * da + gb) * k));
                }
                else
                {
                    d = (d & 0xFF000000u) | (q(dr) << 16) | (q(dg) << 8) | q(db);
                }
            }

            // 2) сами панели: сглаживание 4x4, градиент, блик, светлый край
            for (const Face& f : faces)
            {
                int hits = 0;

                for (int sy = 0; sy < 4; sy++)
                {
                    for (int sx = 0; sx < 4; sx++)
                    {
                        hits += Inside(f, x + (sx + 0.5) / 4, y + (sy + 0.5) / 4) ? 1 : 0;
                    }
                }

                if (!hits)
                {
                    continue;
                }

                double minY = 1e9, maxY = -1e9;

                for (int i = 0; i < f.n; i++)
                {
                    minY = std::min(minY, f.v[i].y);
                    maxY = std::max(maxY, f.v[i].y);
                }

                double t = std::clamp((y - minY) / std::max(1.0, maxY - minY), 0.0, 1.0);
                double r = Channel(f.top, 16) * (1 - t) + Channel(f.bottom, 16) * t;
                double g = Channel(f.top, 8) * (1 - t) + Channel(f.bottom, 8) * t;
                double b = Channel(f.top, 0) * (1 - t) + Channel(f.bottom, 0) * t;

                // стеклянный блик в верхней трети панели
                double shine = t < 0.42 ? 0.22 * (1 - t / 0.42) : 0;

                r += (1 - r) * shine;
                g += (1 - g) * shine;
                b += (1 - b) * shine;

                // светящаяся кромка
                double edge = EdgeDistance(f, x + 0.5, y + 0.5);
                double rim = std::exp(-edge / std::max(0.8, s * 0.018)) * 0.85;

                r += (Channel(f.rim, 16) - r) * rim;
                g += (Channel(f.rim, 8) - g) * rim;
                b += (Channel(f.rim, 0) - b) * rim;

                if (opaque)
                {
                    double a = hits / 16.0;
                    auto q = [](double v) { return (uint32_t)std::clamp((int)std::lround(v * 255), 0, 255); };

                    d = (d & 0xFF000000u) | (q(Channel(d, 16) * (1 - a) + r * a) << 16) | (q(Channel(d, 8) * (1 - a) + g * a) << 8) |
                        q(Channel(d, 0) * (1 - a) + b * a);
                }
                else
                {
                    Over(d, r, g, b, hits / 16.0);
                }
            }
        }
    }
}


// ============================================================
// PNG и ICO
// ============================================================

namespace
{
    uint32_t Crc(const uint8_t* p, size_t n, uint32_t c = 0xFFFFFFFF)
    {
        for (size_t i = 0; i < n; i++)
        {
            c ^= p[i];

            for (int k = 0; k < 8; k++)
            {
                c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1)));
            }
        }

        return c;
    }

    void Be32(std::vector<uint8_t>& v, uint32_t x)
    {
        v.push_back((uint8_t)(x >> 24)); v.push_back((uint8_t)(x >> 16)); v.push_back((uint8_t)(x >> 8)); v.push_back((uint8_t)x);
    }

    void Le32(std::vector<uint8_t>& v, uint32_t x)
    {
        v.push_back((uint8_t)x); v.push_back((uint8_t)(x >> 8)); v.push_back((uint8_t)(x >> 16)); v.push_back((uint8_t)(x >> 24));
    }

    void Le16(std::vector<uint8_t>& v, uint16_t x)
    {
        v.push_back((uint8_t)x); v.push_back((uint8_t)(x >> 8));
    }

    std::vector<uint8_t> Png(const uint32_t* argb, int w, int h)
    {
        std::vector<uint8_t> raw;

        for (int y = 0; y < h; y++)
        {
            raw.push_back(0);

            for (int x = 0; x < w; x++)
            {
                uint32_t c = argb[(size_t)y * w + x];

                raw.push_back((uint8_t)(c >> 16));
                raw.push_back((uint8_t)(c >> 8));
                raw.push_back((uint8_t)c);
                raw.push_back((uint8_t)(c >> 24));
            }
        }

        // zlib без сжатия: блоки «stored» по 65535 байт
        std::vector<uint8_t> z = { 0x78, 0x01 };
        uint32_t a = 1, b = 0;

        for (uint8_t c : raw)
        {
            a = (a + c) % 65521;
            b = (b + a) % 65521;
        }

        for (size_t at = 0; at < raw.size() || at == 0;)
        {
            size_t n = std::min<size_t>(65535, raw.size() - at);
            bool last = at + n >= raw.size();

            z.push_back(last ? 1 : 0);
            Le16(z, (uint16_t)n);
            Le16(z, (uint16_t)~n);
            z.insert(z.end(), raw.begin() + at, raw.begin() + at + n);
            at += n;

            if (last)
            {
                break;
            }
        }

        Be32(z, (b << 16) | a);

        std::vector<uint8_t> out = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };

        auto chunk = [&](const char* type, const std::vector<uint8_t>& data)
        {
            Be32(out, (uint32_t)data.size());

            size_t start = out.size();

            out.insert(out.end(), type, type + 4);
            out.insert(out.end(), data.begin(), data.end());
            Be32(out, ~Crc(out.data() + start, out.size() - start));
        };

        std::vector<uint8_t> ihdr;

        Be32(ihdr, (uint32_t)w);
        Be32(ihdr, (uint32_t)h);
        ihdr.insert(ihdr.end(), { 8, 6, 0, 0, 0 });

        chunk("IHDR", ihdr);
        chunk("IDAT", z);
        chunk("IEND", {});

        return out;
    }

    std::filesystem::path Utf8Path(const std::string& s)
    {
        return std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(s.data()), s.size()));
    }

    bool Save(const std::filesystem::path& path, const std::vector<uint8_t>& data)
    {
        std::error_code ec;

        std::filesystem::create_directories(path.parent_path(), ec);

        FILE* f = nullptr;

#ifdef _WIN32
        if (_wfopen_s(&f, path.wstring().c_str(), L"wb") != 0 || !f)
#else
        if (!(f = std::fopen(path.string().c_str(), "wb")))
#endif
        {
            return false;
        }

        bool ok = std::fwrite(data.data(), 1, data.size(), f) == data.size();

        std::fclose(f);
        return ok;
    }

    // эмблема на прозрачном фоне, куб занимает fill от размера
    std::vector<uint32_t> Icon(int size, double fill, bool background)
    {
        std::vector<uint32_t> px((size_t)size * size, 0);

        if (background)
        {
            PcEmblem::Background(px.data(), size, size, size * 0.5, size * 0.45);

            for (uint32_t& c : px)
            {
                c |= 0xFF000000u;
            }
        }

        PcEmblem::Draw(px.data(), size, size, size * 0.5, size * 0.5, size * fill * 0.5, false);

        if (background)
        {
            // скруглённые углы (как у плиток) — после рисования, чтобы свечение не вылезало в углы
            double r = size * 0.2;

            for (int y = 0; y < size; y++)
            {
                for (int x = 0; x < size; x++)
                {
                    double dx = std::max({ r - x - 0.5, x + 0.5 - (size - r), 0.0 });
                    double dy = std::max({ r - y - 0.5, y + 0.5 - (size - r), 0.0 });
                    double a = std::clamp(r - std::sqrt(dx * dx + dy * dy) + 0.5, 0.0, 1.0);

                    uint32_t& c = px[(size_t)y * size + x];
                    c = (c & 0xFFFFFF) | ((uint32_t)std::lround(a * ((c >> 24) & 0xFF)) << 24);
                }
            }
        }

        return px;
    }
}


bool PcEmblem::WritePng(const std::string& path, const uint32_t* argb, int width, int height)
{
    return Save(Utf8Path(path), Png(argb, width, height));
}


bool PcEmblem::WriteIcons(const std::string& dirText)
{
    std::filesystem::path dir = Utf8Path(dirText);

    // ICO: PNG внутри (Windows Vista и новее)
    const int sizes[] = { 16, 24, 32, 48, 64, 128, 256 };
    std::vector<std::vector<uint8_t>> images;

    for (int s : sizes)
    {
        std::vector<uint32_t> px = Icon(s, s <= 32 ? 0.96 : 0.82, s > 32);
        images.push_back(Png(px.data(), s, s));
    }

    std::vector<uint8_t> ico;

    Le16(ico, 0);
    Le16(ico, 1);
    Le16(ico, (uint16_t)images.size());

    uint32_t offset = 6 + 16 * (uint32_t)images.size();

    for (size_t i = 0; i < images.size(); i++)
    {
        ico.push_back((uint8_t)(sizes[i] >= 256 ? 0 : sizes[i]));
        ico.push_back((uint8_t)(sizes[i] >= 256 ? 0 : sizes[i]));
        ico.push_back(0);
        ico.push_back(0);
        Le16(ico, 1);
        Le16(ico, 32);
        Le32(ico, (uint32_t)images[i].size());
        Le32(ico, offset);
        offset += (uint32_t)images[i].size();
    }

    for (const auto& img : images)
    {
        ico.insert(ico.end(), img.begin(), img.end());
    }

    bool ok = Save(dir / "dimobox.ico", ico);

    // Android: передний план адаптивной иконки (108dp, куб в безопасной зоне 66dp) и картинка для заставки
    const struct { const char* folder; int size; } android[] =
    {
        { "mipmap-mdpi", 108 }, { "mipmap-hdpi", 162 }, { "mipmap-xhdpi", 216 }, { "mipmap-xxhdpi", 324 }, { "mipmap-xxxhdpi", 432 },
    };

    for (const auto& a : android)
    {
        std::vector<uint32_t> px = Icon(a.size, 0.56, false);
        ok = Save(dir / "android" / a.folder / "ic_launcher_fg.png", Png(px.data(), a.size, a.size)) && ok;
    }

    // большая картинка: фон, куб и подпись рисует приложение (для README и магазина)
    std::vector<uint32_t> big = Icon(512, 0.82, true);
    ok = Save(dir / "dimobox-512.png", Png(big.data(), 512, 512)) && ok;

    return ok;
}
