#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <objidl.h>

#include <algorithm>
namespace Gdiplus
{
    using std::min;
    using std::max;
}
#include <gdiplus.h>

#include "PcControlBar.h"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>

#pragma comment(lib, "gdiplus.lib")


using namespace Gdiplus;

namespace
{
    double NowMs()
    {
        using namespace std::chrono;

        return (double)duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count() / 1000.0;
    }

    double Ease(double t)
    {
        t = std::clamp(t, 0.0, 1.0);
        return 1.0 - (1.0 - t) * (1.0 - t) * (1.0 - t);
    }

    Color Rgba(int r, int g, int b, int a) { return Color((BYTE)a, (BYTE)r, (BYTE)g, (BYTE)b); }

    void RoundRect(GraphicsPath& path, REAL x, REAL y, REAL w, REAL h, REAL r)
    {
        REAL d = r * 2;

        path.AddArc(x, y, d, d, 180, 90);
        path.AddArc(x + w - d, y, d, d, 270, 90);
        path.AddArc(x + w - d, y + h - d, d, d, 0, 90);
        path.AddArc(x, y + h - d, d, d, 90, 90);
        path.CloseFigure();
    }

    // ---- значки 20x20 вокруг (cx, cy) ----

    void IconHdd(Graphics& g, Pen& pen, REAL cx, REAL cy, bool busy)
    {
        GraphicsPath p;

        RoundRect(p, cx - 9, cy - 6, 18, 12, 2.5f);
        g.DrawPath(&pen, &p);
        g.DrawLine(&pen, cx - 6, cy + 2, cx + 1, cy + 2);

        SolidBrush led(busy ? Rgba(80, 230, 120, 255) : Rgba(90, 110, 130, 255));

        g.FillEllipse(&led, cx + 4, cy - 0.5f, 4.0f, 4.0f);
    }

    void IconCd(Graphics& g, Pen& pen, REAL cx, REAL cy, bool busy)
    {
        g.DrawEllipse(&pen, cx - 8, cy - 8, 16.0f, 16.0f);
        g.DrawEllipse(&pen, cx - 2.5f, cy - 2.5f, 5.0f, 5.0f);

        if (busy)
        {
            SolidBrush led(Rgba(80, 230, 120, 255));

            g.FillEllipse(&led, cx + 5, cy + 5, 4.5f, 4.5f);
        }
    }

    void IconFloppy(Graphics& g, Pen& pen, REAL cx, REAL cy)
    {
        GraphicsPath p;

        p.AddLine(cx - 8, cy - 8, cx + 5, cy - 8);
        p.AddLine(cx + 5, cy - 8, cx + 8, cy - 5);
        p.AddLine(cx + 8, cy - 5, cx + 8, cy + 8);
        p.AddLine(cx + 8, cy + 8, cx - 8, cy + 8);
        p.CloseFigure();
        g.DrawPath(&pen, &p);
        g.DrawRectangle(&pen, cx - 4, cy - 8, 7.0f, 5.0f);
        g.DrawRectangle(&pen, cx - 5, cy + 2, 10.0f, 6.0f);
    }

    void IconFolder(Graphics& g, Pen& pen, REAL cx, REAL cy)
    {
        GraphicsPath p;

        p.AddLine(cx - 9, cy - 6, cx - 3, cy - 6);
        p.AddLine(cx - 3, cy - 6, cx - 1, cy - 3);
        p.AddLine(cx - 1, cy - 3, cx + 9, cy - 3);
        p.AddLine(cx + 9, cy - 3, cx + 9, cy + 7);
        p.AddLine(cx + 9, cy + 7, cx - 9, cy + 7);
        p.CloseFigure();
        g.DrawPath(&pen, &p);

        // стрелки «туда-обратно»
        g.DrawLine(&pen, cx - 4, cy + 1, cx + 4, cy + 1);
        g.DrawLine(&pen, cx + 2, cy - 1, cx + 4, cy + 1);
        g.DrawLine(&pen, cx - 4, cy + 4, cx + 4, cy + 4);
        g.DrawLine(&pen, cx - 2, cy + 6, cx - 4, cy + 4);
    }

    void IconNet(Graphics& g, Pen& pen, REAL cx, REAL cy, bool on)
    {
        g.DrawEllipse(&pen, cx - 8, cy - 8, 16.0f, 16.0f);
        g.DrawEllipse(&pen, cx - 3.5f, cy - 8, 7.0f, 16.0f);
        g.DrawLine(&pen, cx - 8, cy, cx + 8, cy);

        if (!on)
        {
            Pen red(Rgba(240, 80, 80, 255), 2.2f);

            g.DrawLine(&red, cx - 9, cy + 9, cx + 9, cy - 9);
        }
    }

    void IconSound(Graphics& g, Pen& pen, REAL cx, REAL cy, bool on)
    {
        PointF body[] = { { cx - 9, cy - 3 }, { cx - 5, cy - 3 }, { cx, cy - 8 }, { cx, cy + 8 }, { cx - 5, cy + 3 }, { cx - 9, cy + 3 } };

        g.DrawPolygon(&pen, body, 6);

        if (on)
        {
            g.DrawArc(&pen, cx - 4, cy - 5, 10.0f, 10.0f, -50, 100);
            g.DrawArc(&pen, cx - 6, cy - 9, 16.0f, 18.0f, -50, 100);
        }
        else
        {
            Pen red(Rgba(240, 80, 80, 255), 2.2f);

            g.DrawLine(&red, cx + 3, cy - 4, cx + 9, cy + 4);
            g.DrawLine(&red, cx + 9, cy - 4, cx + 3, cy + 4);
        }
    }

    void IconPause(Graphics& g, Pen& pen, REAL cx, REAL cy, bool paused)
    {
        Color ink;

        pen.GetColor(&ink);

        SolidBrush white(ink);

        if (paused)
        {
            PointF play[] = { { cx - 5, cy - 8 }, { cx + 8, cy }, { cx - 5, cy + 8 } };

            g.FillPolygon(&white, play, 3);
        }
        else
        {
            g.FillRectangle(&white, cx - 7, cy - 8, 5.0f, 16.0f);
            g.FillRectangle(&white, cx + 2, cy - 8, 5.0f, 16.0f);
        }
    }

    void IconReset(Graphics& g, Pen& pen, REAL cx, REAL cy)
    {
        g.DrawArc(&pen, cx - 8, cy - 8, 16.0f, 16.0f, -60, 300);

        SolidBrush white(Rgba(235, 242, 250, 255));
        PointF head[] = { { cx + 5, cy - 11 }, { cx + 9, cy - 4 }, { cx + 1, cy - 4 } };

        g.FillPolygon(&white, head, 3);
    }

    void IconKeys(Graphics& g, Pen& pen, REAL cx, REAL cy)
    {
        GraphicsPath p;

        RoundRect(p, cx - 10, cy - 6, 20, 12, 2);
        g.DrawPath(&pen, &p);

        SolidBrush white(Rgba(235, 242, 250, 255));

        for (int i = 0; i < 4; i++)
        {
            g.FillRectangle(&white, cx - 7 + i * 4.0f, cy - 3, 2.0f, 2.0f);
        }

        g.FillRectangle(&white, cx - 5, cy + 2, 10.0f, 2.0f);
    }

    void IconPower(Graphics& g, Pen& pen, REAL cx, REAL cy)
    {
        g.DrawArc(&pen, cx - 8, cy - 7, 16.0f, 16.0f, -55, 290);
        g.DrawLine(&pen, cx, cy - 10, cx, cy - 1);
    }

    void IconCamera(Graphics& g, Pen& pen, REAL cx, REAL cy)
    {
        GraphicsPath p;

        RoundRect(p, cx - 10, cy - 5, 20, 13, 2.5f);
        g.DrawPath(&pen, &p);
        g.DrawEllipse(&pen, cx - 4, cy - 2, 8.0f, 8.0f);
        g.DrawLine(&pen, cx - 4, cy - 5, cx - 2, cy - 8);
        g.DrawLine(&pen, cx - 2, cy - 8, cx + 3, cy - 8);
        g.DrawLine(&pen, cx + 3, cy - 8, cx + 5, cy - 5);
    }

    void IconSnapshot(Graphics& g, Pen& pen, REAL cx, REAL cy)
    {
        // стопка: снимок состояния
        GraphicsPath a;
        GraphicsPath b;

        RoundRect(a, cx - 7, cy - 4, 15, 12, 2);
        RoundRect(b, cx - 10, cy - 8, 15, 12, 2);
        g.DrawPath(&pen, &b);
        g.DrawPath(&pen, &a);

        SolidBrush white(Rgba(235, 242, 250, 255));

        g.FillEllipse(&white, cx - 2, cy, 5.0f, 5.0f);
    }

    void IconFull(Graphics& g, Pen& pen, REAL cx, REAL cy)
    {
        REAL s = 8;
        REAL k = 4;

        g.DrawLine(&pen, cx - s, cy - s + k, cx - s, cy - s);
        g.DrawLine(&pen, cx - s, cy - s, cx - s + k, cy - s);
        g.DrawLine(&pen, cx + s - k, cy - s, cx + s, cy - s);
        g.DrawLine(&pen, cx + s, cy - s, cx + s, cy - s + k);
        g.DrawLine(&pen, cx + s, cy + s - k, cx + s, cy + s);
        g.DrawLine(&pen, cx + s, cy + s, cx + s - k, cy + s);
        g.DrawLine(&pen, cx - s + k, cy + s, cx - s, cy + s);
        g.DrawLine(&pen, cx - s, cy + s, cx - s, cy + s - k);
    }

    void IconCrt(Graphics& g, Pen& pen, REAL cx, REAL cy)
    {
        // монитор со строками развёртки
        GraphicsPath p;

        RoundRect(p, cx - 10, cy - 8, 20, 14, 2.5f);
        g.DrawPath(&pen, &p);
        g.DrawLine(&pen, cx - 6, cy - 4, cx + 6, cy - 4);
        g.DrawLine(&pen, cx - 6, cy - 1, cx + 6, cy - 1);
        g.DrawLine(&pen, cx - 6, cy + 2, cx + 6, cy + 2);
        g.DrawLine(&pen, cx, cy + 6, cx, cy + 9);
        g.DrawLine(&pen, cx - 4, cy + 9, cx + 4, cy + 9);
    }
}



PcControlBar::PcControlBar()
{
    GdiplusStartupInput input;
    ULONG_PTR token = 0;

    if (GdiplusStartup(&token, &input, nullptr) == Ok)
    {
        gdiplus = token;
    }

    lastMs = NowMs();
}


PcControlBar::~PcControlBar()
{
    if (gdiplus)
    {
        GdiplusShutdown(gdiplus);
    }
}


bool PcControlBar::Animate(bool show)
{
    double now = NowMs();
    double dt = std::clamp(now - lastMs, 0.0, 100.0);

    lastMs = now;

    // выезд за ~180 мс, уход за ~260 мс
    shown = show ? std::min(1.0, shown + dt / 180.0) : std::max(0.0, shown - dt / 260.0);

    for (auto& h : hover)
    {
        h.second = std::max(0.0, h.second - dt / 160.0);
    }

    return shown > 0.0;
}


int PcControlBar::Shown() const
{
    return (int)std::lround(Height * Ease(shown));
}


uint8_t PcControlBar::Alpha() const
{
    return (uint8_t)std::lround(255.0 * Ease(std::min(1.0, shown * 1.4)));
}


PcControlBar::Id PcControlBar::Hit(int x, int y) const
{
    int top = outHeight - Shown();

    for (const Rect& r : rects)
    {
        if (x >= r.x0 && x < r.x1 && y >= top + r.y0 && y < top + r.y1)
        {
            return r.id;
        }
    }

    return None;
}


bool PcControlBar::Anchor(Id id, int& x, int& y) const
{
    for (const Rect& r : rects)
    {
        if (r.id == id)
        {
            x = (r.x0 + r.x1) / 2;
            y = outHeight - Shown() + r.y0;
            return true;
        }
    }

    return false;
}


void PcControlBar::Render(int w, int outH, const std::vector<Item>& items, const std::wstring& status, int px, int py)
{
    width = std::max(w, 1);
    outHeight = outH;
    pixels.assign((size_t)width * Height, 0);
    rects.clear();

    if (!gdiplus)
    {
        return;
    }

    Bitmap bitmap(width, Height, width * 4, PixelFormat32bppPARGB, (BYTE*)pixels.data());
    Graphics g(&bitmap);

    g.SetSmoothingMode(SmoothingModeAntiAlias);
    g.SetTextRenderingHint(TextRenderingHintAntiAliasGridFit);
    g.SetPixelOffsetMode(PixelOffsetModeHalf);

    // фон: тёмное стекло с градиентом и светлой кромкой
    {
        LinearGradientBrush back(PointF(0, 0), PointF(0, (REAL)Height), Rgba(38, 46, 60, 236), Rgba(20, 25, 33, 246));

        g.FillRectangle(&back, 0, 0, width, Height);

        Pen edge(Rgba(110, 160, 230, 150), 1.0f);

        g.DrawLine(&edge, 0.0f, 0.5f, (REAL)width, 0.5f);
    }

    FontFamily family(L"Segoe UI");
    Font font(&family, 12.0f, FontStyleRegular, UnitPixel);
    Font bold(&family, 12.0f, FontStyleBold, UnitPixel);
    SolidBrush text(Rgba(232, 238, 246, 255));
    SolidBrush dim(Rgba(150, 165, 185, 255));
    StringFormat format;

    format.SetLineAlignment(StringAlignmentCenter);
    format.SetFormatFlags(StringFormatFlagsNoWrap);
    format.SetTrimming(StringTrimmingEllipsisCharacter);

    int top = outH - (int)std::lround(Height * Ease(shown));
    int localY = py - top;

    std::wstring tip;

    REAL x = 8;
    const REAL itemH = 34;
    const REAL itemY = (Height - itemH) / 2 + 1;

    // справа — состояние или подсказка; на кнопки — остальное место
    REAL rightW = std::min<REAL>(300.0f, width * 0.28f);

    for (const Item& it : items)
    {
        if (it.group)
        {
            Pen sep(Rgba(90, 105, 125, 200), 1.0f);

            g.DrawLine(&sep, x + 3, itemY + 6, x + 3, itemY + itemH - 6);
            x += 9;
        }

        RectF measured;

        if (!it.label.empty())
        {
            g.MeasureString(it.label.c_str(), -1, &font, PointF(0, 0), &measured);
        }

        REAL labelW = it.label.empty() ? 0 : std::min<REAL>(measured.Width, 130.0f);
        REAL w = 34 + (labelW > 0 ? labelW + 6 : 0);

        if (x + w > width - rightW)
        {
            break;
        }

        bool over = px >= x && px < x + w && localY >= itemY && localY < itemY + itemH;
        double& h = hover[(int)it.id];

        if (over)
        {
            h = std::min(1.0, h + 0.35);
            tip = it.tip;
        }

        // кнопка: подсветка под указателем (плавная), у выключенного носителя — тусклая
        if (h > 0.01)
        {
            GraphicsPath pill;

            RoundRect(pill, x, itemY, w, itemH, 8);

            SolidBrush glow(Rgba(80, 140, 230, (int)(110 * Ease(h))));
            Pen ring(Rgba(130, 180, 255, (int)(160 * Ease(h))), 1.0f);

            g.FillPath(&glow, &pill);
            g.DrawPath(&ring, &pill);
        }

        Color ink = it.enabled ? Rgba(235, 242, 250, 255) : Rgba(130, 145, 165, 255);
        Pen pen(ink, 1.8f);

        pen.SetLineJoin(LineJoinRound);
        pen.SetStartCap(LineCapRound);
        pen.SetEndCap(LineCapRound);

        REAL cx = x + 17;
        REAL cy = itemY + itemH / 2;

        switch (it.id)
        {
        case Hdd: IconHdd(g, pen, cx, cy, it.busy); break;
        case Cd: IconCd(g, pen, cx, cy, it.busy); break;
        case Floppy: IconFloppy(g, pen, cx, cy); break;
        case Shared: IconFolder(g, pen, cx, cy); break;
        case Net: IconNet(g, pen, cx, cy, it.enabled); break;
        case Sound: IconSound(g, pen, cx, cy, it.enabled); break;
        case Pause: IconPause(g, pen, cx, cy, !it.enabled); break;
        case Reset: IconReset(g, pen, cx, cy); break;
        case CtrlAltDel: IconKeys(g, pen, cx, cy); break;
        case Power: IconPower(g, pen, cx, cy); break;
        case Snapshot: IconSnapshot(g, pen, cx, cy); break;
        case Shot: IconCamera(g, pen, cx, cy); break;
        case Full: IconFull(g, pen, cx, cy); break;
        case Crt: IconCrt(g, pen, cx, cy); break;
        default: break;
        }

        if (labelW > 0)
        {
            RectF box(x + 31, itemY, labelW + 2, itemH);

            g.DrawString(it.label.c_str(), -1, &font, box, &format, it.enabled ? &text : &dim);
        }

        rects.push_back({ it.id, (int)x, (int)itemY, (int)(x + w), (int)(itemY + itemH) });
        x += w + 4;
    }

    // справа: подсказка кнопки под указателем или состояние машины
    {
        StringFormat right;

        right.SetAlignment(StringAlignmentFar);
        right.SetLineAlignment(StringAlignmentCenter);
        right.SetFormatFlags(StringFormatFlagsNoWrap);
        right.SetTrimming(StringTrimmingEllipsisCharacter);

        RectF box((REAL)width - rightW - 12, 0, rightW, (REAL)Height);

        if (!tip.empty())
        {
            g.DrawString(tip.c_str(), -1, &bold, box, &right, &text);
        }
        else
        {
            SolidBrush accent(Rgba(150, 200, 255, 255));

            g.DrawString(status.c_str(), -1, &font, box, &right, &accent);
        }
    }

    g.Flush();

    // PARGB -> ARGB: SDL смешивает с обычной (не умноженной) прозрачностью
    for (uint32_t& p : pixels)
    {
        uint32_t a = p >> 24;

        if (a == 0 || a == 255)
        {
            continue;
        }

        uint32_t r = std::min<uint32_t>(255, ((p >> 16) & 0xFF) * 255 / a);
        uint32_t gg = std::min<uint32_t>(255, ((p >> 8) & 0xFF) * 255 / a);
        uint32_t b = std::min<uint32_t>(255, (p & 0xFF) * 255 / a);

        p = (a << 24) | (r << 16) | (gg << 8) | b;
    }
}


// --bar-shot <файл.bmp>: панель поверх серого фона (проверка внешнего вида без окна)
int SaveControlBarShot(const char* path)
{
    PcControlBar bar;

    for (int i = 0; i < 20; i++)
    {
        bar.Animate(true);
        Sleep(15);
    }

    std::vector<PcControlBar::Item> items =
    {
        { PcControlBar::Hdd, L"disk.ddi", L"", true, true, false },
        { PcControlBar::Cd, L"Windows 98 SE.iso", L"", true, false, false },
        { PcControlBar::Floppy, L"-", L"", false, false, false },
        { PcControlBar::Shared, L"Обмен", L"", true, false, false },
        { PcControlBar::Net, L"", L"", true, false, false },
        { PcControlBar::Sound, L"", L"", false, false, false },
        { PcControlBar::Pause, L"", L"", true, false, true },
        { PcControlBar::Reset, L"", L"", true, false, false },
        { PcControlBar::CtrlAltDel, L"", L"", true, false, false },
        { PcControlBar::Power, L"", L"", true, false, false },
        { PcControlBar::Snapshot, L"", L"", true, false, true },
        { PcControlBar::Shot, L"", L"", true, false, false },
        { PcControlBar::Full, L"", L"", true, false, false },
        { PcControlBar::Crt, L"", L"", true, false, false },
    };

    const int w = 1280;
    const int h = 120;

    bar.Render(w, h, items, L"1920 × 1080   ·   845 MIPS", 250, h - 24);

    std::vector<uint32_t> image((size_t)w * h);

    for (int y = 0; y < h; y++)
    {
        for (int x = 0; x < w; x++)
        {
            uint32_t back = 0xFF000000u | ((uint32_t)(40 + y) << 16) | ((uint32_t)(90 + y / 2) << 8) | (uint32_t)(160 + x % 60);
            uint32_t color = back;

            if (y >= h - PcControlBar::Height)
            {
                uint32_t p = bar.Pixels()[(size_t)(y - (h - PcControlBar::Height)) * w + x];
                uint32_t a = p >> 24;

                auto mix = [&](int shift) { return (((p >> shift) & 0xFF) * a + ((back >> shift) & 0xFF) * (255 - a)) / 255; };

                color = 0xFF000000u | (mix(16) << 16) | (mix(8) << 8) | mix(0);
            }

            image[(size_t)y * w + x] = color;
        }
    }

    FILE* f = nullptr;

    if (fopen_s(&f, path, "wb") != 0 || !f)
    {
        return 1;
    }

    uint32_t size = (uint32_t)(w * h * 4);
    uint8_t header[54] = { 'B', 'M' };
    uint32_t file = 54 + size;
    int32_t height = -h;

    std::memcpy(header + 2, &file, 4);
    header[10] = 54;
    header[14] = 40;
    std::memcpy(header + 18, &w, 4);
    std::memcpy(header + 22, &height, 4);
    header[26] = 1;
    header[28] = 32;
    std::memcpy(header + 34, &size, 4);

    fwrite(header, 1, 54, f);
    fwrite(image.data(), 4, image.size(), f);
    fclose(f);

    return 0;
}
