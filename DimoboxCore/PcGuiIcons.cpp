// Значки Dimobox Core: сглаженные рисунки из простых фигур (расстояние до края -> прозрачность).
// Рисуются один раз на размер и цвет и хранятся в кэше; значок .dapp берётся из icon.bmp рядом с ним,
// из строки «-- icon: имя» в начале файла или по имени файла, иначе — цветная плитка с первой буквой.
#include "PcGui.h"
#include "PcGuiText.h"

#include <algorithm>
#include <cmath>
#include <map>
#include <mutex>
#include <tuple>
#include <cstdlib>

namespace
{
    struct V { float x, y; };

    float Len(float x, float y) { return std::sqrt(x * x + y * y); }

    float Box(float px, float py, float x0, float y0, float x1, float y1, float r)
    {
        float cx = (x0 + x1) / 2, cy = (y0 + y1) / 2;
        float qx = std::fabs(px - cx) - ((x1 - x0) / 2 - r);
        float qy = std::fabs(py - cy) - ((y1 - y0) / 2 - r);
        return Len(std::max(qx, 0.0f), std::max(qy, 0.0f)) + std::min(std::max(qx, qy), 0.0f) - r;
    }

    float Circle(float px, float py, float cx, float cy, float r) { return Len(px - cx, py - cy) - r; }

    float Segment(float px, float py, float ax, float ay, float bx, float by, float w)
    {
        float dx = bx - ax, dy = by - ay;
        float t = std::clamp(((px - ax) * dx + (py - ay) * dy) / std::max(1e-6f, dx * dx + dy * dy), 0.0f, 1.0f);
        return Len(px - ax - dx * t, py - ay - dy * t) - w / 2;
    }

    // выпуклый многоугольник (вершины по часовой стрелке в экранных координатах)
    float Poly(float px, float py, std::initializer_list<V> pts)
    {
        std::vector<V> p(pts);
        float d = -1e9f;
        for (size_t i = 0; i < p.size(); i++)
        {
            V a = p[i], b = p[(i + 1) % p.size()];
            float ex = b.x - a.x, ey = b.y - a.y, l = std::max(1e-6f, Len(ex, ey));
            d = std::max(d, ((px - a.x) * ey - (py - a.y) * ex) / l);
        }
        return d;
    }

    uint32_t Mix(uint32_t a, uint32_t b, float t)
    {
        t = std::clamp(t, 0.0f, 1.0f);
        auto ch = [&](int s) { return (uint32_t)(((a >> s) & 255) * (1 - t) + ((b >> s) & 255) * t + 0.5f) << s; };
        return ch(16) | ch(8) | ch(0);
    }

    uint32_t Lighter(uint32_t c, float t) { return Mix(c, 0xFFFFFF, t); }
    uint32_t Darker(uint32_t c, float t) { return Mix(c, 0x000000, t); }

    // холст значка: ARGB, слои кладутся поверх с покрытием по расстоянию до края
    struct Canvas
    {
        int s;
        std::vector<uint32_t> px;
        explicit Canvas(int size) : s(size), px((size_t)size * size, 0) {}

        template <typename D, typename C>
        void Layer(D dist, C color, float alpha = 1.0f)
        {
            for (int y = 0; y < s; y++)
            {
                for (int x = 0; x < s; x++)
                {
                    float u = (x + 0.5f) / s, v = (y + 0.5f) / s;
                    float cov = std::clamp(0.5f - dist(u, v) * s, 0.0f, 1.0f) * alpha;
                    if (cov <= 0) continue;
                    uint32_t& dst = px[(size_t)y * s + x];
                    float da = (dst >> 24) / 255.0f;
                    float oa = cov + da * (1 - cov);
                    uint32_t c = color(u, v);
                    uint32_t rgb = oa > 0 ? Mix(dst & 0xFFFFFF, c, cov / oa) : c;
                    dst = ((uint32_t)(oa * 255 + 0.5f) << 24) | rgb;
                }
            }
        }

        template <typename D>
        void Solid(D dist, uint32_t color, float alpha = 1.0f) { Layer(dist, [color](float, float) { return color; }, alpha); }

        // плитка: скруглённый квадрат с градиентом и мягкой тенью снизу
        void Tile(uint32_t color)
        {
            Solid([](float u, float v) { return Box(u, v, 0.07f, 0.10f, 0.93f, 0.97f, 0.20f); }, 0x000000, 0.25f);
            uint32_t top = Lighter(color, 0.22f), bottom = Darker(color, 0.12f);
            Layer([](float u, float v) { return Box(u, v, 0.06f, 0.06f, 0.94f, 0.94f, 0.20f); },
                [top, bottom](float, float v) { return Mix(top, bottom, (v - 0.06f) / 0.88f); });
            // блик сверху
            Solid([](float u, float v) { return std::max(Box(u, v, 0.06f, 0.06f, 0.94f, 0.94f, 0.20f), v - 0.42f); }, 0xFFFFFF, 0.10f);
        }
    };

    const uint32_t W = 0xFFFFFF;

    void Paint(Canvas& c, int kind, uint32_t color)
    {
        using K = PcCoreGui::IconKind;
        switch ((K)kind)
        {
        case K::Folder:
            c.Solid([](float u, float v) { return Box(u, v, 0.08f, 0.16f, 0.48f, 0.40f, 0.06f); }, 0xD39A2C);
            c.Layer([](float u, float v) { return Box(u, v, 0.08f, 0.26f, 0.92f, 0.86f, 0.08f); },
                [](float, float v) { return Mix(0xFFD877, 0xF0B43C, (v - 0.26f) / 0.6f); });
            c.Solid([](float u, float v) { return Box(u, v, 0.08f, 0.32f, 0.92f, 0.36f, 0.02f); }, 0xFFF0C0, 0.6f);
            return;
        case K::Disc:
            c.Layer([](float u, float v) { return Circle(u, v, 0.5f, 0.5f, 0.44f); },
                [](float u, float v) { return Mix(0xE8EEF6, 0xA9B8CC, (u + v) / 2); });
            c.Solid([](float u, float v) { return std::fabs(Circle(u, v, 0.5f, 0.5f, 0.30f)) - 0.05f; }, 0x9FD3F7, 0.6f);
            c.Solid([](float u, float v) { return Circle(u, v, 0.5f, 0.5f, 0.10f); }, 0x5A6B82);
            c.Solid([](float u, float v) { return Circle(u, v, 0.5f, 0.5f, 0.05f); }, 0xF0F2F5);
            return;
        default:
            break;
        }

        c.Tile(color);
        switch ((K)kind)
        {
        case K::Notepad:
        case K::Writer:
            c.Solid([](float u, float v) { return Box(u, v, 0.26f, 0.18f, 0.74f, 0.82f, 0.05f); }, W);
            for (int i = 0; i < 4; i++)
            {
                float y = 0.32f + i * 0.12f, x1 = i == 3 ? 0.52f : 0.64f;
                c.Solid([y, x1](float u, float v) { return Box(u, v, 0.34f, y - 0.025f, x1, y + 0.025f, 0.02f); }, color);
            }
            return;
        case K::Sheets:
            c.Solid([](float u, float v) { return Box(u, v, 0.22f, 0.22f, 0.78f, 0.78f, 0.05f); }, W);
            for (int i = 1; i < 4; i++)
            {
                float t = 0.22f + i * 0.14f;
                c.Solid([t](float u, float v) { return Box(u, v, 0.22f, t - 0.012f, 0.78f, t + 0.012f, 0); }, color);
            }
            c.Solid([](float u, float v) { return Box(u, v, 0.40f, 0.22f, 0.425f, 0.78f, 0); }, color);
            c.Solid([](float u, float v) { return Box(u, v, 0.22f, 0.22f, 0.78f, 0.36f, 0.05f); }, color, 0.45f);
            return;
        case K::Slides:
            c.Solid([](float u, float v) { return Box(u, v, 0.16f, 0.24f, 0.84f, 0.68f, 0.04f); }, W);
            c.Solid([](float u, float v) { return Segment(u, v, 0.5f, 0.68f, 0.5f, 0.80f, 0.05f); }, W);
            c.Solid([](float u, float v) { return Segment(u, v, 0.36f, 0.82f, 0.64f, 0.82f, 0.05f); }, W);
            c.Solid([](float u, float v) { return Box(u, v, 0.28f, 0.48f, 0.36f, 0.60f, 0.01f); }, color);
            c.Solid([](float u, float v) { return Box(u, v, 0.42f, 0.38f, 0.50f, 0.60f, 0.01f); }, color);
            c.Solid([](float u, float v) { return Box(u, v, 0.56f, 0.32f, 0.64f, 0.60f, 0.01f); }, color);
            return;
        case K::Cube:
            c.Solid([](float u, float v) { return Poly(u, v, { {0.5f, 0.18f}, {0.80f, 0.33f}, {0.5f, 0.48f}, {0.20f, 0.33f} }); }, Lighter(color, 0.75f));
            c.Solid([](float u, float v) { return Poly(u, v, { {0.20f, 0.33f}, {0.5f, 0.48f}, {0.5f, 0.84f}, {0.20f, 0.68f} }); }, Lighter(color, 0.45f));
            c.Solid([](float u, float v) { return Poly(u, v, { {0.5f, 0.48f}, {0.80f, 0.33f}, {0.80f, 0.68f}, {0.5f, 0.84f} }); }, W);
            return;
        case K::Console:
            c.Solid([](float u, float v) { return Segment(u, v, 0.24f, 0.32f, 0.42f, 0.48f, 0.08f); }, W);
            c.Solid([](float u, float v) { return Segment(u, v, 0.42f, 0.48f, 0.24f, 0.64f, 0.08f); }, W);
            c.Solid([](float u, float v) { return Box(u, v, 0.48f, 0.62f, 0.76f, 0.70f, 0.03f); }, W);
            return;
        case K::Code:
            c.Solid([](float u, float v) { return Segment(u, v, 0.36f, 0.30f, 0.20f, 0.50f, 0.07f); }, W);
            c.Solid([](float u, float v) { return Segment(u, v, 0.20f, 0.50f, 0.36f, 0.70f, 0.07f); }, W);
            c.Solid([](float u, float v) { return Segment(u, v, 0.64f, 0.30f, 0.80f, 0.50f, 0.07f); }, W);
            c.Solid([](float u, float v) { return Segment(u, v, 0.80f, 0.50f, 0.64f, 0.70f, 0.07f); }, W);
            c.Solid([](float u, float v) { return Segment(u, v, 0.56f, 0.24f, 0.44f, 0.76f, 0.06f); }, W, 0.85f);
            return;
        case K::Music:
            c.Solid([](float u, float v) { return Circle(u, v, 0.34f, 0.70f, 0.10f); }, W);
            c.Solid([](float u, float v) { return Circle(u, v, 0.66f, 0.62f, 0.10f); }, W);
            c.Solid([](float u, float v) { return Box(u, v, 0.40f, 0.26f, 0.45f, 0.70f, 0); }, W);
            c.Solid([](float u, float v) { return Box(u, v, 0.72f, 0.20f, 0.77f, 0.62f, 0); }, W);
            c.Solid([](float u, float v) { return Poly(u, v, { {0.40f, 0.26f}, {0.77f, 0.18f}, {0.77f, 0.30f}, {0.40f, 0.38f} }); }, W);
            return;
        case K::Calc:
            c.Solid([](float u, float v) { return Box(u, v, 0.26f, 0.18f, 0.74f, 0.82f, 0.06f); }, W);
            c.Solid([](float u, float v) { return Box(u, v, 0.32f, 0.24f, 0.68f, 0.36f, 0.02f); }, color);
            for (int i = 0; i < 9; i++)
            {
                float x = 0.36f + (i % 3) * 0.14f, y = 0.47f + (i / 3) * 0.12f;
                c.Solid([x, y](float u, float v) { return Box(u, v, x - 0.04f, y - 0.035f, x + 0.04f, y + 0.035f, 0.01f); }, i == 8 ? 0xE0533D : Darker(color, 0.1f));
            }
            return;
        case K::System:
            c.Solid([](float u, float v) { return Box(u, v, 0.18f, 0.22f, 0.82f, 0.64f, 0.05f); }, W);
            c.Solid([](float u, float v) { return Box(u, v, 0.23f, 0.27f, 0.77f, 0.59f, 0.02f); }, Darker(color, 0.25f));
            c.Solid([](float u, float v) { return Box(u, v, 0.44f, 0.64f, 0.56f, 0.74f, 0); }, W);
            c.Solid([](float u, float v) { return Box(u, v, 0.32f, 0.74f, 0.68f, 0.80f, 0.03f); }, W);
            c.Solid([](float u, float v) { return Segment(u, v, 0.30f, 0.52f, 0.42f, 0.40f, 0.05f); }, 0x7CF0A8);
            c.Solid([](float u, float v) { return Segment(u, v, 0.42f, 0.40f, 0.52f, 0.48f, 0.05f); }, 0x7CF0A8);
            c.Solid([](float u, float v) { return Segment(u, v, 0.52f, 0.48f, 0.70f, 0.34f, 0.05f); }, 0x7CF0A8);
            return;
        case K::Browser:
            c.Solid([](float u, float v) { return std::fabs(Circle(u, v, 0.5f, 0.5f, 0.30f)) - 0.035f; }, W);
            c.Solid([](float u, float v) { return Box(u, v, 0.20f, 0.485f, 0.80f, 0.515f, 0); }, W);
            c.Solid([](float u, float v) { return std::fabs(Len((u - 0.5f) * 2.4f, v - 0.5f) - 0.30f) / 2.4f - 0.015f; }, W);
            c.Solid([](float u, float v) { return std::max(Box(u, v, 0.26f, 0.34f, 0.74f, 0.37f, 0), Circle(u, v, 0.5f, 0.5f, 0.3f)); }, W);
            c.Solid([](float u, float v) { return std::max(Box(u, v, 0.26f, 0.63f, 0.74f, 0.66f, 0), Circle(u, v, 0.5f, 0.5f, 0.3f)); }, W);
            return;
        case K::Paint:
            c.Solid([](float u, float v) { return Segment(u, v, 0.70f, 0.24f, 0.40f, 0.56f, 0.10f); }, W);
            c.Solid([](float u, float v) { return Circle(u, v, 0.34f, 0.66f, 0.12f); }, 0xFFE082);
            c.Solid([](float u, float v) { return Circle(u, v, 0.30f, 0.70f, 0.06f); }, 0xFF7043);
            return;
        case K::Clock:
        case K::Stopwatch:
            c.Solid([](float u, float v) { return Circle(u, v, 0.5f, 0.54f, 0.30f); }, W);
            if ((K)kind == K::Stopwatch)
            {
                c.Solid([](float u, float v) { return Box(u, v, 0.45f, 0.14f, 0.55f, 0.22f, 0.02f); }, W);
            }
            c.Solid([](float u, float v) { return Segment(u, v, 0.5f, 0.54f, 0.5f, 0.34f, 0.05f); }, color);
            c.Solid([](float u, float v) { return Segment(u, v, 0.5f, 0.54f, 0.64f, 0.60f, 0.05f); }, color);
            c.Solid([](float u, float v) { return Circle(u, v, 0.5f, 0.54f, 0.04f); }, Darker(color, 0.3f));
            return;
        case K::Snake:
            c.Solid([](float u, float v) { return Segment(u, v, 0.24f, 0.70f, 0.56f, 0.70f, 0.12f); }, W);
            c.Solid([](float u, float v) { return Segment(u, v, 0.56f, 0.70f, 0.56f, 0.40f, 0.12f); }, W);
            c.Solid([](float u, float v) { return Segment(u, v, 0.56f, 0.40f, 0.36f, 0.40f, 0.12f); }, W);
            c.Solid([](float u, float v) { return Circle(u, v, 0.36f, 0.40f, 0.08f); }, W);
            c.Solid([](float u, float v) { return Circle(u, v, 0.34f, 0.38f, 0.02f); }, Darker(color, 0.4f));
            c.Solid([](float u, float v) { return Circle(u, v, 0.76f, 0.30f, 0.06f); }, 0xFF5252);
            return;
        case K::Photos:
            c.Solid([](float u, float v) { return Box(u, v, 0.18f, 0.24f, 0.82f, 0.76f, 0.05f); }, W);
            c.Solid([](float u, float v) { return Poly(u, v, { {0.22f, 0.72f}, {0.42f, 0.44f}, {0.60f, 0.72f} }); }, Darker(color, 0.1f));
            c.Solid([](float u, float v) { return Poly(u, v, { {0.46f, 0.72f}, {0.62f, 0.52f}, {0.78f, 0.72f} }); }, color);
            c.Solid([](float u, float v) { return Circle(u, v, 0.66f, 0.36f, 0.06f); }, 0xFFC107);
            return;
        case K::Player:
        case K::Video:
            if ((K)kind == K::Video)
            {
                c.Solid([](float u, float v) { return Box(u, v, 0.16f, 0.26f, 0.84f, 0.74f, 0.06f); }, W);
                c.Solid([](float u, float v) { return Poly(u, v, { {0.42f, 0.36f}, {0.64f, 0.50f}, {0.42f, 0.64f} }); }, color);
            }
            else
            {
                c.Solid([](float u, float v) { return Circle(u, v, 0.5f, 0.5f, 0.30f); }, W);
                c.Solid([](float u, float v) { return Poly(u, v, { {0.43f, 0.36f}, {0.65f, 0.50f}, {0.43f, 0.64f} }); }, color);
            }
            return;
        case K::Settings:
            for (int i = 0; i < 8; i++)
            {
                float a = i * 3.14159265f / 4, ca = std::cos(a), sa = std::sin(a);
                c.Solid([ca, sa](float u, float v) { return Segment(u, v, 0.5f, 0.5f, 0.5f + ca * 0.30f, 0.5f + sa * 0.30f, 0.12f); }, W);
            }
            c.Solid([](float u, float v) { return Circle(u, v, 0.5f, 0.5f, 0.22f); }, W);
            c.Solid([](float u, float v) { return Circle(u, v, 0.5f, 0.5f, 0.09f); }, color);
            return;
        case K::Store:
            c.Solid([](float u, float v) { return Box(u, v, 0.22f, 0.36f, 0.78f, 0.80f, 0.06f); }, W);
            c.Solid([](float u, float v) { return std::max(std::fabs(Circle(u, v, 0.5f, 0.36f, 0.14f)) - 0.035f, v - 0.36f); }, W);
            c.Solid([](float u, float v) { return Segment(u, v, 0.5f, 0.46f, 0.5f, 0.68f, 0.07f); }, color);
            c.Solid([](float u, float v) { return Segment(u, v, 0.40f, 0.58f, 0.5f, 0.68f, 0.07f); }, color);
            c.Solid([](float u, float v) { return Segment(u, v, 0.60f, 0.58f, 0.5f, 0.68f, 0.07f); }, color);
            return;
        case K::Mines:
            c.Solid([](float u, float v) { return Circle(u, v, 0.5f, 0.54f, 0.20f); }, 0x1E2633);
            for (int i = 0; i < 4; i++)
            {
                float a = i * 3.14159265f / 4, ca = std::cos(a), sa = std::sin(a);
                c.Solid([ca, sa](float u, float v) { return Segment(u, v, 0.5f - ca * 0.30f, 0.54f - sa * 0.30f, 0.5f + ca * 0.30f, 0.54f + sa * 0.30f, 0.05f); }, 0x1E2633);
            }
            c.Solid([](float u, float v) { return Circle(u, v, 0.44f, 0.48f, 0.05f); }, W);
            return;
        case K::Game:
            c.Solid([](float u, float v) { return Box(u, v, 0.14f, 0.34f, 0.86f, 0.72f, 0.17f); }, W);
            c.Solid([](float u, float v) { return Box(u, v, 0.26f, 0.49f, 0.42f, 0.55f, 0.01f); }, color);
            c.Solid([](float u, float v) { return Box(u, v, 0.31f, 0.44f, 0.37f, 0.60f, 0.01f); }, color);
            c.Solid([](float u, float v) { return Circle(u, v, 0.64f, 0.46f, 0.045f); }, 0xE0533D);
            c.Solid([](float u, float v) { return Circle(u, v, 0.73f, 0.56f, 0.045f); }, 0x3AA867);
            return;
        case K::Blocks:
        {
            const float cells[][2] = { {0, 2}, {1, 2}, {2, 2}, {1, 1}, {3, 2}, {3, 1}, {3, 0} };
            const uint32_t colors[] = { 0xFFD54F, 0xFFD54F, 0xFFD54F, 0xFFD54F, W, W, W };
            for (int i = 0; i < 7; i++)
            {
                float x = 0.20f + cells[i][0] * 0.15f, y = 0.30f + cells[i][1] * 0.15f;
                c.Solid([x, y](float u, float v) { return Box(u, v, x, y, x + 0.135f, y + 0.135f, 0.02f); }, colors[i]);
            }
            return;
        }
        case K::Numbers:
            for (int i = 0; i < 4; i++)
            {
                float x = 0.20f + (i % 2) * 0.31f, y = 0.20f + (i / 2) * 0.31f;
                c.Solid([x, y](float u, float v) { return Box(u, v, x, y, x + 0.28f, y + 0.28f, 0.04f); }, i == 3 ? 0xFFD54F : W, i == 0 ? 0.55f : 1.0f);
            }
            return;
        case K::TicTac:
            c.Solid([](float u, float v) { return Box(u, v, 0.40f, 0.18f, 0.43f, 0.82f, 0.01f); }, W);
            c.Solid([](float u, float v) { return Box(u, v, 0.57f, 0.18f, 0.60f, 0.82f, 0.01f); }, W);
            c.Solid([](float u, float v) { return Box(u, v, 0.18f, 0.40f, 0.82f, 0.43f, 0.01f); }, W);
            c.Solid([](float u, float v) { return Box(u, v, 0.18f, 0.57f, 0.82f, 0.60f, 0.01f); }, W);
            c.Solid([](float u, float v) { return Segment(u, v, 0.22f, 0.22f, 0.34f, 0.34f, 0.04f); }, 0xFFD54F);
            c.Solid([](float u, float v) { return Segment(u, v, 0.34f, 0.22f, 0.22f, 0.34f, 0.04f); }, 0xFFD54F);
            c.Solid([](float u, float v) { return std::fabs(Circle(u, v, 0.5f, 0.5f, 0.055f)) - 0.02f; }, W);
            c.Solid([](float u, float v) { return Segment(u, v, 0.66f, 0.66f, 0.78f, 0.78f, 0.04f); }, 0xFFD54F);
            c.Solid([](float u, float v) { return Segment(u, v, 0.78f, 0.66f, 0.66f, 0.78f, 0.04f); }, 0xFFD54F);
            return;
        case K::Help:
            c.Solid([](float u, float v) { return std::max(std::fabs(Circle(u, v, 0.5f, 0.38f, 0.14f)) - 0.05f, (v < 0.40f || u > 0.5f) ? -1.0f : 1.0f); }, W);
            c.Solid([](float u, float v) { return Segment(u, v, 0.62f, 0.44f, 0.5f, 0.56f, 0.10f); }, W);
            c.Solid([](float u, float v) { return Segment(u, v, 0.5f, 0.56f, 0.5f, 0.62f, 0.10f); }, W);
            c.Solid([](float u, float v) { return Circle(u, v, 0.5f, 0.76f, 0.06f); }, W);
            return;
        case K::Tasks:
            for (int i = 0; i < 3; i++)
            {
                float y = 0.28f + i * 0.18f;
                c.Solid([y](float u, float v) { return Box(u, v, 0.22f, y, 0.78f, y + 0.12f, 0.03f); }, W);
                c.Solid([y, i](float u, float v) { return Box(u, v, 0.26f, y + 0.035f, 0.26f + 0.12f * (3 - i), y + 0.085f, 0.02f); }, Lighter(0x3AA867, 0.1f));
            }
            return;
        default:
            return;
        }
    }

    struct CacheKey
    {
        int kind, size;
        uint32_t color;
        bool operator<(const CacheKey& o) const { return std::tie(kind, size, color) < std::tie(o.kind, o.size, o.color); }
    };

    std::mutex cacheLock;
    std::map<CacheKey, std::vector<uint32_t>> cache;

    const std::vector<uint32_t>& Rendered(int kind, int size, uint32_t color)
    {
        std::lock_guard<std::mutex> lock(cacheLock);
        auto& slot = cache[{ kind, size, color }];
        if (slot.empty())
        {
            Canvas c(size);
            Paint(c, kind, color);
            slot = std::move(c.px);
            if (cache.size() > 400) { auto keep = slot; cache.clear(); return cache[{ kind, size, color }] = std::move(keep); }
        }
        return slot;
    }

    std::string Lower(std::string s)
    {
        for (char& ch : s) ch = (char)std::tolower((unsigned char)ch);
        return s;
    }

    uint32_t HashColor(const std::string& s)
    {
        static const uint32_t palette[] = { 0x3D8BE8, 0x8A5BD6, 0xD9468F, 0xE0533D, 0xF57C00, 0x3AA867, 0x00A99D, 0x1F9BD1, 0x5C6BC0, 0xC62828 };
        uint32_t h = 2166136261u;
        for (char ch : s) h = (h ^ (uint8_t)std::tolower((unsigned char)ch)) * 16777619u;
        return palette[h % 10];
    }
}

void PcCoreGui::Blit(const uint32_t* argb, int w, int h, int x, int y, int size)
{
    uint32_t* fb = Frame();
    int x0 = 0, y0 = 0, x1 = width, y1 = height;
    if (textClipW >= 0)
    {
        x0 = std::max(x0, textClipX); y0 = std::max(y0, textClipY);
        x1 = std::min(x1, textClipX + textClipW); y1 = std::min(y1, textClipY + textClipH);
    }
    for (int dy = 0; dy < size; dy++)
    {
        int py = y + dy;
        if (py < y0 || py >= y1) continue;
        const uint32_t* src = argb + (size_t)(dy * h / size) * w;
        for (int dx = 0; dx < size; dx++)
        {
            int px = x + dx;
            if (px < x0 || px >= x1) continue;
            uint32_t s = src[dx * w / size];
            uint32_t a = s >> 24;
            if (!a) continue;
            uint32_t& d = fb[(size_t)py * width + px];
            d = a == 255 ? (s & 0xFFFFFF) : Mix(d, s & 0xFFFFFF, a / 255.0f);
        }
    }
}

void PcCoreGui::DrawIcon(int kind, int x, int y, int size, uint32_t color, const std::string& letter)
{
    if (size < 8) return;
    size = std::min(size, 128);
    const auto& img = Rendered(kind, size, color);
    Blit(img.data(), size, size, x, y, size);
    if (kind == (int)IconKind::Letter && !letter.empty())
    {
        PcGuiText::Utf8Scope utf8;
        int style = size >= 40 ? 3 : (size >= 24 ? 1 : 0);
        int tw = TextWidth(letter, style);
        int th = style == 3 ? 24 : 16;
        TextStyle(x + (size - tw) / 2, y + (size - th) / 2, letter, 0xFFFFFF, style);
    }
}

int PcCoreGui::AppIconKind(int app)
{
    static const IconKind kinds[] =
    {
        IconKind::Notepad, IconKind::Mines, IconKind::Console, IconKind::Music, IconKind::Calc, IconKind::System,
        IconKind::Browser, IconKind::Paint, IconKind::Clock, IconKind::Snake, IconKind::Photos, IconKind::Player,
        IconKind::Video, IconKind::Settings, IconKind::Code, IconKind::Code, IconKind::Code, IconKind::Code, IconKind::Store,
    };
    if (app >= 0 && app < (int)(sizeof(kinds) / sizeof(kinds[0]))) return (int)kinds[app];
    return (int)IconKind::Folder;
}

// по слову («writer», «doom» ...) — встроенный рисунок и цвет
bool PcCoreGui::IconByName(const std::string& word, int& kind, uint32_t& color)
{
    using K = PcCoreGui::IconKind;
    static const struct { const char* key; K kind; uint32_t color; } table[] =
    {
        { "writer", K::Writer, 0x2F6FD0 }, { "text", K::Writer, 0x2F6FD0 }, { "doc", K::Writer, 0x2F6FD0 }, { "note", K::Notepad, 0x3D8BE8 },
        { "sheet", K::Sheets, 0x1E8E4E }, { "table", K::Sheets, 0x1E8E4E }, { "calc", K::Calc, 0x3AA867 },
        { "slide", K::Slides, 0xE06A2C }, { "present", K::Slides, 0xE06A2C },
        { "graphics", K::Cube, 0x6A4FC8 }, { "cube", K::Cube, 0x6A4FC8 }, { "3d", K::Cube, 0x6A4FC8 }, { "gpu", K::Cube, 0x6A4FC8 },
        { "doom", K::Game, 0xB0302A }, { "quake", K::Game, 0x7A5A2E }, { "game", K::Game, 0x8E44AD },
        { "block", K::Blocks, 0x3949AB }, { "tetr", K::Blocks, 0x3949AB }, { "2048", K::Numbers, 0xE08E2C }, { "number", K::Numbers, 0xE08E2C },
        { "stopwatch", K::Stopwatch, 0x00897B }, { "timer", K::Stopwatch, 0x00897B }, { "clock", K::Clock, 0x5C6BC0 },
        { "tictac", K::TicTac, 0xD9468F }, { "xo", K::TicTac, 0xD9468F }, { "snake", K::Snake, 0x43A047 },
        { "paint", K::Paint, 0xD9468F }, { "draw", K::Paint, 0xD9468F }, { "music", K::Music, 0xE0533D }, { "player", K::Player, 0xF57C00 },
        { "video", K::Video, 0xC62828 }, { "photo", K::Photos, 0x00A99D }, { "image", K::Photos, 0x00A99D },
        { "browser", K::Browser, 0x1F9BD1 }, { "web", K::Browser, 0x1F9BD1 }, { "console", K::Console, 0x1E2633 }, { "term", K::Console, 0x1E2633 },
        { "setting", K::Settings, 0x546E7A }, { "system", K::System, 0x8A5BD6 }, { "store", K::Store, 0x25A36F }, { "help", K::Help, 0x1F9BD1 },
        { "task", K::Tasks, 0x37474F }, { "code", K::Code, 0x008C96 }, { "dev", K::Code, 0x008C96 }, { "mine", K::Mines, 0x6B7A8F },
    };
    std::string w = Lower(word);
    for (const auto& t : table)
    {
        if (w.find(t.key) != std::string::npos) { kind = (int)t.kind; color = t.color; return true; }
    }
    return false;
}

const PcCoreGui::DappIcon& PcCoreGui::DappInfo(char drive, const std::string& path)
{
    std::string key = std::string(1, drive) + ":" + Lower(path);
    auto found = dappIcons.find(key);
    if (found != dappIcons.end()) return found->second;
    if (dappIcons.size() > 256) dappIcons.clear();

    DappIcon info;
    size_t slash = path.find_last_of("/\\");
    std::string folder = slash == std::string::npos ? "" : path.substr(0, slash + 1);
    std::string name = slash == std::string::npos ? path : path.substr(slash + 1);
    std::string base = name.size() > 5 ? name.substr(0, name.size() - 5) : name;
    PcVolume* volume = VolumeOf(drive);

    std::string header;
    std::vector<uint8_t> data;
    if (volume && volume->ReadFile(path, data))
    {
        header.assign(data.begin(), data.begin() + std::min<size_t>(data.size(), 16384));
    }
    // название: dimo.title('...') или dimo.title("...")
    size_t t = header.find("dimo.title(");
    if (t != std::string::npos && t + 12 < header.size())
    {
        char q = header[t + 11];
        size_t end = (q == '\'' || q == '"') ? header.find(q, t + 12) : std::string::npos;
        if (end != std::string::npos && end - (t + 12) < 80) info.title = header.substr(t + 12, end - (t + 12));
    }
    if (info.title.empty()) info.title = base;
    // в папке APPS/<id>-<версия>/main.dapp имя берётся из папки
    std::string word = base;
    if (Lower(base) == "main" && !folder.empty())
    {
        std::string f = folder.substr(0, folder.size() - 1);
        size_t s2 = f.find_last_of("/\\");
        word = s2 == std::string::npos ? f : f.substr(s2 + 1);
    }

    info.kind = (int)IconKind::Letter;
    info.color = HashColor(word);
    bool known = false;
    size_t ic = header.find("-- icon:");
    if (ic != std::string::npos && ic < 2048)
    {
        size_t e = header.find_first_of("\r\n", ic);
        std::string spec = header.substr(ic + 8, (e == std::string::npos ? header.size() : e) - (ic + 8));
        known = IconByName(spec, info.kind, info.color);
        size_t hash = spec.find('#');
        if (hash != std::string::npos && hash + 7 <= spec.size()) info.color = (uint32_t)std::strtoul(spec.substr(hash + 1, 6).c_str(), nullptr, 16);
    }
    if (!known) known = IconByName(word, info.kind, info.color);
    if (!known && !info.title.empty() && info.title != base) known = IconByName(info.title, info.kind, info.color);

    // первая буква названия (UTF-8: целый символ)
    if (!info.title.empty())
    {
        unsigned char c0 = (unsigned char)info.title[0];
        size_t n = c0 < 0x80 ? 1 : (c0 >> 5) == 6 ? 2 : (c0 >> 4) == 14 ? 3 : 4;
        info.letter = info.title.substr(0, std::min(n, info.title.size()));
        if (n == 1) info.letter[0] = (char)std::toupper(c0);
        else if (n == 2 && c0 == 0xD0 && info.title.size() > 1 && (unsigned char)info.title[1] >= 0xB0) info.letter[1] = (char)((unsigned char)info.title[1] - 0x20);
        else if (n == 2 && c0 == 0xD1 && info.title.size() > 1 && (unsigned char)info.title[1] >= 0x80 && (unsigned char)info.title[1] <= 0x8F)
        {
            info.letter[0] = (char)0xD0; info.letter[1] = (char)((unsigned char)info.title[1] + 0x20);
        }
    }

    // свой рисунок: <имя>.bmp или icon.bmp рядом (24/32 бита, до 256x256)
    for (const std::string& candidate : { folder + base + ".bmp", folder + "icon.bmp" })
    {
        std::vector<uint8_t> bmp;
        if (!volume || !volume->ReadFile(candidate, bmp) || bmp.size() < 54 || bmp[0] != 'B' || bmp[1] != 'M' || bmp.size() > 300000) continue;
        auto rd32 = [&](size_t o) { return (int32_t)(bmp[o] | bmp[o + 1] << 8 | bmp[o + 2] << 16 | (uint32_t)bmp[o + 3] << 24); };
        int off = rd32(10), bw = rd32(18), bh = rd32(22), bpp = bmp[28] | bmp[29] << 8, comp = rd32(30);
        bool flip = bh > 0;
        bh = std::abs(bh);
        if (bw <= 0 || bw > 256 || bh <= 0 || bh > 256 || (bpp != 24 && bpp != 32) || (comp != 0 && comp != 3)) continue;
        size_t stride = ((size_t)bw * (bpp / 8) + 3) & ~(size_t)3;
        if ((size_t)off + stride * bh > bmp.size()) continue;
        info.bmp.resize((size_t)bw * bh);
        bool anyAlpha = false;
        for (int yy = 0; yy < bh; yy++)
        {
            const uint8_t* row = bmp.data() + off + stride * (flip ? bh - 1 - yy : yy);
            for (int xx = 0; xx < bw; xx++)
            {
                const uint8_t* p = row + xx * (bpp / 8);
                uint32_t a = bpp == 32 ? p[3] : 255;
                anyAlpha = anyAlpha || (bpp == 32 && a != 0);
                uint32_t rgb = (uint32_t)p[2] << 16 | p[1] << 8 | p[0];
                if (rgb == 0xFF00FF) a = 0;    // пурпурный — прозрачный
                info.bmp[(size_t)yy * bw + xx] = a << 24 | rgb;
            }
        }
        if (bpp == 32 && !anyAlpha)
        {
            for (auto& p : info.bmp) if ((p & 0xFFFFFF) != 0xFF00FF) p |= 0xFF000000u;
        }
        info.bw = bw;
        info.bh = bh;
        break;
    }
    return dappIcons[key] = std::move(info);
}

void PcCoreGui::DrawDappIcon(char drive, const std::string& path, int x, int y, int size)
{
    const DappIcon& info = DappInfo(drive, path);
    if (!info.bmp.empty())
    {
        Blit(info.bmp.data(), info.bw, info.bh, x, y, size);
        return;
    }
    DrawIcon(info.kind, x, y, size, info.color, info.letter);
}
