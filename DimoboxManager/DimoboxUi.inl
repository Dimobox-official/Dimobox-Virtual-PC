// Новый вид менеджера: стена машин-карточек и выезжающая снизу панель действий.
// Вся поверхность рисуется самостоятельно (GDI+ с альфа-каналом), темы и анимации — здесь. Подключается внутрь
// безымянного пространства имён DimoboxManager.cpp, прежние список и кнопки остаются скрытыми: это модель выбора и состояния.

// ------------------------------------------------------------
// Темы
// ------------------------------------------------------------

struct UiTheme
{
    const wchar_t* id;
    const wchar_t* titleEn;
    const wchar_t* titleRu;
    uint32_t bgTop, bgBottom;       // ARGB; для стекла — прозрачные
    uint32_t glowA, glowB;          // световые пятна на фоне
    uint32_t card, cardHover, cardStroke, dock;
    uint32_t text, dim;
    uint32_t accentA, accentB;      // градиент акцента
    uint32_t onAccent;
    int radius;                     // скругление карточек
    bool glass, mono, scan;
};

const UiTheme gThemes[] =
{
    { L"aurora", L"Aurora", L"Аврора", 0xFF0B0E1E, 0xFF12102A, 0x667C5CFF, 0x5521D4FD, 0xFF171B33, 0xFF20254A, 0x33FFFFFF, 0xF21A1E3C,
        0xFFF2F4FF, 0xFF9AA2C8, 0xFF7C5CFF, 0xFF21D4FD, 0xFFFFFFFF, 16, false, false, false },
    { L"sunset", L"Sunset", L"Закат", 0xFF1A0C1F, 0xFF261022, 0x77FF5F6D, 0x55FFC371, 0xFF2A1630, 0xFF3A1D3A, 0x33FFD7B0, 0xF2301A34,
        0xFFFFF4EC, 0xFFCFA8A8, 0xFFFF5F6D, 0xFFFFC371, 0xFF1A0C1F, 22, false, false, false },
    { L"mint", L"Mint paper", L"Мятная бумага", 0xFFF4F6EE, 0xFFE6EFE6, 0x5548D6A8, 0x44FFD36E, 0xFFFFFFFF, 0xFFFFFFFF, 0x22102820, 0xF8FFFFFF,
        0xFF15251F, 0xFF62756B, 0xFF00A884, 0xFF38C6D9, 0xFFFFFFFF, 18, false, false, false },
    { L"crt", L"Terminal", L"Терминал", 0xFF050A06, 0xFF071009, 0x2233FF88, 0x1133FF88, 0xFF0A140D, 0xFF0F2015, 0x6633FF88, 0xF60A140D,
        0xFF9CFFB8, 0xFF4E9C68, 0xFF33FF88, 0xFF33FF88, 0xFF04100A, 2, false, true, true },
    { L"aero", L"Aero glass", L"Стекло Aero", 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0xC8FFFFFF, 0xE6FFFFFF, 0x99FFFFFF, 0xD8F4F9FF,
        0xFF0F2036, 0xFF3E5570, 0xFF2B8FE8, 0xFF58D0F5, 0xFFFFFFFF, 10, true, false, false },
};

const int gThemeCount = (int)(sizeof(gThemes) / sizeof(gThemes[0]));
int gThemeIndex = 0;

const UiTheme& Th() { return gThemes[gThemeIndex]; }

// ------------------------------------------------------------
// DWM: стекло Aero (Vista/7), размытие на 8/10, без DWM — обычная тема
// ------------------------------------------------------------

struct UiMargins { int l, r, t, b; };
struct UiAccentPolicy { int state; int flags; int color; int anim; };
struct UiCompositionData { int attribute; void* data; SIZE_T size; };

bool UiCompositionOn()
{
    HMODULE dwm = LoadLibraryW(L"dwmapi.dll");

    if (!dwm)
    {
        return false;
    }

    typedef HRESULT(WINAPI* IsEnabledFn)(BOOL*);
    IsEnabledFn isEnabled = (IsEnabledFn)GetProcAddress(dwm, "DwmIsCompositionEnabled");
    BOOL on = FALSE;

    return isEnabled && SUCCEEDED(isEnabled(&on)) && on;
}

bool gAeroEra = false;

uint32_t UiFormBg();

bool UiIsDark()
{
    uint32_t c = UiFormBg();

    return ((c >> 16 & 255) * 3 + (c >> 8 & 255) * 6 + (c & 255)) / 10 < 128;
}

// заголовок окна — под тему (Windows 10 и новее; на старых вызов просто ничего не делает)
void UiTitleBar(HWND hwnd)
{
    HMODULE dwm = LoadLibraryW(L"dwmapi.dll");

    if (!dwm)
    {
        return;
    }

    typedef HRESULT(WINAPI* SetAttrFn)(HWND, DWORD, const void*, DWORD);
    SetAttrFn setAttr = (SetAttrFn)GetProcAddress(dwm, "DwmSetWindowAttribute");
    BOOL dark = UiIsDark() && !Th().glass;

    if (setAttr && !gAeroEra)
    {
        setAttr(hwnd, 20, &dark, sizeof(dark));
        setAttr(hwnd, 19, &dark, sizeof(dark));
    }
}

void UiApplyGlass(HWND hwnd)
{
    bool glass = Th().glass;

    UiTitleBar(hwnd);

    HMODULE dwm = LoadLibraryW(L"dwmapi.dll");

    if (!dwm)
    {
        return;
    }

    typedef HRESULT(WINAPI* ExtendFn)(HWND, const UiMargins*);
    ExtendFn extend = (ExtendFn)GetProcAddress(dwm, "DwmExtendFrameIntoClientArea");
    UiMargins margins = glass ? UiMargins{ -1, -1, -1, -1 } : UiMargins{ 0, 0, 0, 0 };

    if (extend)
    {
        extend(hwnd, &margins);
    }

    // Windows 8 и новее: своего стекла нет, размытие за окном включается иначе. На Win7 функции нет или она не нужна
    typedef BOOL(WINAPI* AccentFn)(HWND, UiCompositionData*);
    AccentFn accent = (AccentFn)GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetWindowCompositionAttribute");

    if (accent)
    {
        UiAccentPolicy policy{ glass ? 3 : 0, 0, 0, 0 };   // 3 — ACCENT_ENABLE_BLURBEHIND
        UiCompositionData data{ 19, &policy, sizeof(policy) };   // 19 — WCA_ACCENT_POLICY

        accent(hwnd, &data);
    }
}

// ------------------------------------------------------------
// Значки систем: определение по имени
// ------------------------------------------------------------

struct OsLook
{
    const char* icon;       // имя в gOsIcons; nullptr — значок Dimobox
    const wchar_t* title;
    uint32_t color;
};

std::wstring UiLower(std::wstring text)
{
    if (!text.empty())
    {
        CharLowerBuffW(&text[0], (DWORD)text.size());
    }

    return text;
}

bool UiWord(const std::wstring& text, const wchar_t* word)
{
    size_t length = wcslen(word);

    for (size_t at = text.find(word); at != std::wstring::npos; at = text.find(word, at + 1))
    {
        bool left = at == 0 || !IsCharAlphaNumericW(text[at - 1]);
        bool right = at + length >= text.size() || !IsCharAlphaNumericW(text[at + length]);

        if (left && right)
        {
            return true;
        }
    }

    return false;
}

bool UiHas(const std::wstring& text, const wchar_t* part)
{
    return text.find(part) != std::wstring::npos;
}

// «win 10», «win_10», «windows10», «w10», «винда 10»
bool UiWin(const std::wstring& text, const wchar_t* version)
{
    for (const wchar_t* prefix : { L"win", L"windows", L"винд", L"винда", L"виндовс", L"w" })
    {
        for (const wchar_t* gap : { L"", L" ", L"_", L"-" })
        {
            std::wstring need = std::wstring(prefix) + gap + version;
            size_t at = text.find(need);

            if (at != std::wstring::npos && (at + need.size() >= text.size() || !iswdigit(text[at + need.size()])) &&
                (at == 0 || !IsCharAlphaW(text[at - 1])))
            {
                return true;
            }
        }
    }

    return false;
}

const OsLook* UiDetect(const std::wstring& raw)
{
    static const OsLook macos{ "apple", L"macOS", 0xFF5F6368 }, win11{ "win11", L"Windows 11", 0xFFEAF2FB }, win10{ "win10", L"Windows 10", 0xFF0078D4 },
        win8{ "win10", L"Windows 8", 0xFF2D89EF }, win7{ "winwave", L"Windows 7", 0xFF12395F }, vista{ "winwave", L"Windows Vista", 0xFF1C2B3A },
        winxp{ "winwave", L"Windows XP", 0xFF1F5FBF }, win2000{ "win9x", L"Windows 2000", 0xFF3A6EA5 }, winme{ "win9x", L"Windows ME", 0xFF2E6E8E },
        win98{ "win9x", L"Windows 98", 0xFF008080 }, win95{ "win9x", L"Windows 95", 0xFF008080 }, windows{ "win10", L"Windows", 0xFF0078D4 },
        arch{ "arch", L"Arch Linux", 0xFF1793D1 }, ubuntu{ "ubuntu", L"Ubuntu", 0xFFE95420 }, debian{ "debian", L"Debian", 0xFFA80030 },
        fedora{ "fedora", L"Fedora", 0xFF294172 }, mint{ "mint", L"Linux Mint", 0xFF69B53F }, manjaro{ "manjaro", L"Manjaro", 0xFF35BF5C },
        android{ "android", L"Android-x86", 0xFF3DDC84 }, linux{ "linux", L"Linux", 0xFFF5C542 }, dos{ "dos", L"MS-DOS", 0xFF111111 };

    std::wstring t = UiLower(raw);

    if (t.empty()) return nullptr;

    for (const wchar_t* k : { L"macos", L"mac os", L"osx", L"os x", L"hackintosh", L"sonoma", L"sequoia", L"ventura", L"monterey", L"big sur", L"catalina", L"mojave", L"high sierra", L"мак ос", L"макос" })
    {
        if (UiHas(t, k)) return &macos;
    }

    if (UiWin(t, L"11")) return &win11;
    if (UiWin(t, L"10") || UiHas(t, L"десятк")) return &win10;
    if (UiWin(t, L"8.1") || UiWin(t, L"8")) return &win8;
    if (UiWin(t, L"7") || UiHas(t, L"семёрк") || UiHas(t, L"семерк")) return &win7;
    if (UiWord(t, L"vista") || UiHas(t, L"виста")) return &vista;
    if (UiWin(t, L"xp") || UiWord(t, L"xp") || UiWord(t, L"хр")) return &winxp;
    if (UiWin(t, L"2000") || UiWin(t, L"2k")) return &win2000;
    if (UiWin(t, L"me") || UiHas(t, L"millennium")) return &winme;
    if (UiWin(t, L"98")) return &win98;
    if (UiWin(t, L"95")) return &win95;
    if (UiHas(t, L"windows") || UiWord(t, L"win") || UiHas(t, L"винд")) return &windows;
    if (UiHas(t, L"archlinux") || UiHas(t, L"arch linux") || UiWord(t, L"arch") || UiWord(t, L"арч")) return &arch;
    if (UiHas(t, L"manjaro") || UiHas(t, L"манджаро")) return &manjaro;
    if (UiHas(t, L"ubuntu") || UiHas(t, L"убунту")) return &ubuntu;
    if (UiWord(t, L"mint") || UiHas(t, L"минт")) return &mint;
    if (UiHas(t, L"debian") || UiHas(t, L"дебиан")) return &debian;
    if (UiHas(t, L"fedora") || UiHas(t, L"федора")) return &fedora;
    if (UiHas(t, L"android") || UiHas(t, L"андроид")) return &android;

    for (const wchar_t* k : { L"linux", L"линукс", L"opensuse", L"gentoo", L"centos", L"alpine", L"puppy", L"zorin" })
    {
        if (UiHas(t, k)) return &linux;
    }

    if (UiWord(t, L"suse") || UiWord(t, L"kali") || UiWord(t, L"gnu")) return &linux;
    if (UiHas(t, L"ms-dos") || UiHas(t, L"msdos") || UiHas(t, L"freedos") || UiWord(t, L"dos")) return &dos;

    return nullptr;
}

OsLook UiLookOf(const VmConfig& c)
{
    static const OsLook core{ nullptr, L"Dimobox Core", 0 };

    auto file = [](const std::string& path)
    {
        std::wstring w = ToWide(path);
        size_t slash = w.find_last_of(L"\\/");
        return slash == std::wstring::npos ? w : w.substr(slash + 1);
    };

    if (const OsLook* l = UiDetect(ToWide(c.name))) return *l;
    if (const OsLook* l = UiDetect(ToWide(c.icon))) return *l;
    if (const OsLook* l = UiDetect(file(c.cdrom))) return *l;
    if (const OsLook* l = UiDetect(file(c.hdd))) return *l;
    if (c.IsPc()) return OsLook{ nullptr, L"PC (x86)", 0 };
    return core;
}

// ------------------------------------------------------------
// Рисование
// ------------------------------------------------------------

using Gdiplus::Graphics;
using Gdiplus::GraphicsPath;
using Gdiplus::SolidBrush;
using Gdiplus::Pen;
using Gdiplus::Color;
using Gdiplus::RectF;
using Gdiplus::PointF;
using Gdiplus::REAL;

inline float Sc(float v) { return v * gScale; }

Color Col(uint32_t argb, float alpha = 1.0f)
{
    int a = (int)(((argb >> 24) & 255) * std::clamp(alpha, 0.0f, 1.0f));
    return Color((BYTE)a, (BYTE)(argb >> 16), (BYTE)(argb >> 8), (BYTE)argb);
}

uint32_t Mix(uint32_t a, uint32_t b, float t)
{
    auto ch = [&](int s)
    {
        int x = (a >> s) & 255, y = (b >> s) & 255;
        return (uint32_t)(x + (int)((y - x) * t)) << s;
    };
    return ch(24) | ch(16) | ch(8) | ch(0);
}

float EaseOut(float t) { t = std::clamp(t, 0.0f, 1.0f); return 1 - (1 - t) * (1 - t) * (1 - t); }

void RoundPath(GraphicsPath& p, float x, float y, float w, float h, float r)
{
    r = std::min({ r, w / 2, h / 2 });

    if (r <= 0.5f)
    {
        p.AddRectangle(RectF(x, y, w, h));
        return;
    }

    float d = r * 2;

    p.AddArc(x, y, d, d, 180, 90);
    p.AddArc(x + w - d, y, d, d, 270, 90);
    p.AddArc(x + w - d, y + h - d, d, d, 0, 90);
    p.AddArc(x, y + h - d, d, d, 90, 90);
    p.CloseFigure();
}

void FillRound(Graphics& g, float x, float y, float w, float h, float r, uint32_t color, float alpha = 1)
{
    GraphicsPath p;
    RoundPath(p, x, y, w, h, r);
    SolidBrush b(Col(color, alpha));
    g.FillPath(&b, &p);
}

void StrokeRound(Graphics& g, float x, float y, float w, float h, float r, uint32_t color, float width, float alpha = 1)
{
    GraphicsPath p;
    RoundPath(p, x, y, w, h, r);
    Pen pen(Col(color, alpha), width);
    g.DrawPath(&pen, &p);
}

void FillAccent(Graphics& g, float x, float y, float w, float h, float r, float alpha = 1)
{
    GraphicsPath p;
    RoundPath(p, x, y, w, h, r);
    Gdiplus::LinearGradientBrush b(PointF(x, y), PointF(x + std::max(w, 1.0f), y + h), Col(Th().accentA, alpha), Col(Th().accentB, alpha));
    g.FillPath(&b, &p);
}

// ------------------------------------------------------------
// Текст: шрифты по теме
// ------------------------------------------------------------

struct UiFonts
{
    Gdiplus::Font* caption = nullptr;
    Gdiplus::Font* body = nullptr;
    Gdiplus::Font* bold = nullptr;
    Gdiplus::Font* title = nullptr;
    Gdiplus::Font* brand = nullptr;
};

UiFonts gUiFonts;

void UiMakeFonts()
{
    delete gUiFonts.caption; delete gUiFonts.body; delete gUiFonts.bold; delete gUiFonts.title; delete gUiFonts.brand;

    const wchar_t* family = Th().mono ? L"Consolas" : L"Segoe UI";
    Gdiplus::FontFamily test(family);
    const wchar_t* use = test.IsAvailable() ? family : L"Tahoma";
    const Gdiplus::Unit unit = Gdiplus::UnitPixel;

    gUiFonts.caption = new Gdiplus::Font(use, Sc(12), Gdiplus::FontStyleRegular, unit);
    gUiFonts.body = new Gdiplus::Font(use, Sc(13.5f), Gdiplus::FontStyleRegular, unit);
    gUiFonts.bold = new Gdiplus::Font(use, Sc(15.5f), Gdiplus::FontStyleBold, unit);
    gUiFonts.title = new Gdiplus::Font(use, Sc(21), Gdiplus::FontStyleBold, unit);
    gUiFonts.brand = new Gdiplus::Font(use, Sc(25), Gdiplus::FontStyleBold, unit);
}

void Text(Graphics& g, const std::wstring& s, Gdiplus::Font* font, uint32_t color, float x, float y, float w, float h,
    Gdiplus::StringAlignment align = Gdiplus::StringAlignmentNear, float alpha = 1)
{
    Gdiplus::StringFormat f;

    f.SetAlignment(align);
    f.SetLineAlignment(Gdiplus::StringAlignmentCenter);
    f.SetTrimming(Gdiplus::StringTrimmingEllipsisCharacter);
    f.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);

    SolidBrush b(Col(color, alpha));

    g.DrawString(s.c_str(), -1, font, RectF(x, y, w, h), &f, &b);
}

float TextWidth(Graphics& g, const std::wstring& s, Gdiplus::Font* font)
{
    RectF box;

    g.MeasureString(s.c_str(), -1, font, PointF(0, 0), &box);
    return box.Width;
}

// ------------------------------------------------------------
// Значки по путям (те же рисунки, что на Android)
// ------------------------------------------------------------

void ParsePath(GraphicsPath& p, const char* d)
{
    float cx = 0, cy = 0, sx = 0, sy = 0;
    char cmd = 0;
    const char* s = d;

    auto num = [&]() -> float
    {
        while (*s == ' ' || *s == ',') s++;
        char* end = nullptr;
        float v = strtof(s, &end);
        s = end;
        return v;
    };

    while (*s)
    {
        while (*s == ' ' || *s == ',') s++;

        if (!*s) break;

        if ((*s >= 'A' && *s <= 'Z') || (*s >= 'a' && *s <= 'z'))
        {
            cmd = *s++;
        }

        switch (cmd)
        {
        case 'M': cx = sx = num(); cy = sy = num(); p.StartFigure(); cmd = 'L'; break;
        case 'L': { float x = num(), y = num(); p.AddLine(cx, cy, x, y); cx = x; cy = y; break; }
        case 'H': { float x = num(); p.AddLine(cx, cy, x, cy); cx = x; break; }
        case 'V': { float y = num(); p.AddLine(cx, cy, cx, y); cy = y; break; }
        case 'C':
        {
            float a = num(), b = num(), c = num(), e = num(), x = num(), y = num();
            p.AddBezier(cx, cy, a, b, c, e, x, y);
            cx = x; cy = y;
            break;
        }
        case 'a':
        {
            // только половина окружности: a r,r 0 1,0 dx,0
            float rx = num(); num(); num(); num(); num();
            float dx = num(); num();
            float left = std::min(cx, cx + dx);

            p.AddArc(left, cy - rx, rx * 2, rx * 2, dx > 0 ? 180.0f : 0.0f, -180.0f);
            cx += dx;
            break;
        }
        case 'Z': case 'z': p.CloseFigure(); cx = sx; cy = sy; cmd = 0; break;
        default: s++; break;
        }
    }
}

void DrawOsIcon(Graphics& g, const char* name, float x, float y, float size, float alpha = 1)
{
    Gdiplus::Matrix old;

    g.GetTransform(&old);
    g.TranslateTransform(x, y);
    g.ScaleTransform(size / 48.0f, size / 48.0f);

    for (const OsIconPart& part : gOsIconParts)
    {
        if (strcmp(part.icon, name) != 0)
        {
            continue;
        }

        GraphicsPath p;

        ParsePath(p, part.path);

        if (part.width > 0)
        {
            Pen pen(Col(part.color, alpha), part.width);
            pen.SetLineCap(Gdiplus::LineCapRound, Gdiplus::LineCapRound, Gdiplus::DashCapRound);
            pen.SetLineJoin(Gdiplus::LineJoinRound);
            g.DrawPath(&pen, &p);
        }
        else
        {
            SolidBrush b(Col(part.color, alpha));
            g.FillPath(&b, &p);
        }
    }

    g.SetTransform(&old);
}

// кубик Dimobox: фирменный знак, три грани акцентных цветов
void DrawCube(Graphics& g, float x, float y, float size, float alpha = 1)
{
    float s = size;
    PointF top[] = { {x + s / 2, y}, {x + s, y + s * 0.26f}, {x + s / 2, y + s * 0.52f}, {x, y + s * 0.26f} };
    PointF left[] = { {x, y + s * 0.26f}, {x + s / 2, y + s * 0.52f}, {x + s / 2, y + s}, {x, y + s * 0.74f} };
    PointF right[] = { {x + s, y + s * 0.26f}, {x + s / 2, y + s * 0.52f}, {x + s / 2, y + s}, {x + s, y + s * 0.74f} };
    SolidBrush a(Col(Th().accentA, alpha)), b(Col(Th().accentB, alpha)), c(Col(Mix(Th().accentA, 0xFFFFFFFF, 0.45f), alpha));

    g.FillPolygon(&c, top, 4);
    g.FillPolygon(&a, left, 4);
    g.FillPolygon(&b, right, 4);
}

// значки кнопок панели: 24x24
void DrawActionIcon(Graphics& g, int id, float x, float y, float size, uint32_t color, float alpha)
{
    Gdiplus::Matrix old;

    g.GetTransform(&old);
    g.TranslateTransform(x, y);
    g.ScaleTransform(size / 24.0f, size / 24.0f);

    SolidBrush fill(Col(color, alpha));
    Pen pen(Col(color, alpha), 2.0f);

    pen.SetLineCap(Gdiplus::LineCapRound, Gdiplus::LineCapRound, Gdiplus::DashCapRound);
    pen.SetLineJoin(Gdiplus::LineJoinRound);

    GraphicsPath p;

    switch (id)
    {
    case IdStart: ParsePath(p, "M7,4 L20,12 L7,20 Z"); g.FillPath(&fill, &p); break;
    case IdPause: g.FillRectangle(&fill, 6.0f, 4.0f, 4.0f, 16.0f); g.FillRectangle(&fill, 14.0f, 4.0f, 4.0f, 16.0f); break;
    case IdPowerOff: ParsePath(p, "M12,3 V12"); g.DrawPath(&pen, &p); g.DrawArc(&pen, 4.0f, 5.0f, 16.0f, 16.0f, -60.0f, 300.0f); break;
    case IdReset: g.DrawArc(&pen, 4.0f, 4.0f, 16.0f, 16.0f, -30.0f, 290.0f); ParsePath(p, "M20,3 V9 H14"); g.DrawPath(&pen, &p); break;
    case IdSettings: ParsePath(p, "M4,7 H14 M18,7 H20 M4,17 H6 M10,17 H20"); g.DrawPath(&pen, &p); g.DrawEllipse(&pen, 14.0f, 5.0f, 4.0f, 4.0f); g.DrawEllipse(&pen, 6.0f, 15.0f, 4.0f, 4.0f); break;
    case IdClone: ParsePath(p, "M9,9 H20 V20 H9 Z M5,15 H4 V4 H15 V5"); g.DrawPath(&pen, &p); break;
    case IdDelete: ParsePath(p, "M4,7 H20 M9,7 V4 H15 V7 M6,7 L7,20 H17 L18,7"); g.DrawPath(&pen, &p); break;
    case IdOpenFolder: ParsePath(p, "M3,7 H10 L12,9 H21 V19 H3 Z"); g.DrawPath(&pen, &p); break;
    case IdNew: ParsePath(p, "M12,5 V19 M5,12 H19"); g.DrawPath(&pen, &p); break;
    default: break;
    }

    g.SetTransform(&old);
}

// ------------------------------------------------------------
// Состояние поверхности
// ------------------------------------------------------------

struct UiCard
{
    float hover = 0, select = 0, appear = 0, x = 0, y = 0;
};

struct UiButton
{
    int id;
    const wchar_t* en;
    const wchar_t* ru;
    const wchar_t* uk;
    RECT rc;
    float hover;
};

UiButton gDockButtons[] =
{
    { IdStart, L"Start", L"Запустить", L"Запустити", {}, 0 },
    { IdPause, L"Pause", L"Пауза", L"Пауза", {}, 0 },
    { IdReset, L"Reset", L"Сброс", L"Скидання", {}, 0 },
    { IdPowerOff, L"Power off", L"Выключить", L"Вимкнути", {}, 0 },
    { IdSettings, L"Settings", L"Настройки", L"Налаштування", {}, 0 },
    { IdClone, L"Clone", L"Клон", L"Клон", {}, 0 },
    { IdDelete, L"Delete", L"Удалить", L"Видалити", {}, 0 },
};

std::vector<UiCard> gCards;

float gDock = 0, gScroll = 0, gScrollTarget = 0, gContentHeight = 0, gPulse = 0, gNewHover = 0, gMenuHover = 0, gThemeHover = 0;
float gStartup = 0;
int gHoverCard = -1;
int gHoverId = 0;
RECT gNewRc{}, gMenuRc{}, gThemeRc{}, gViewRc{};
float gViewHover = 0;
bool gTimerOn = false;
DWORD gLastTick = 0;
const UINT_PTR UiTimer = 7;

// кэш фона (градиент и световые пятна): считать их на каждый кадр дорого
void* gBgBits = nullptr;
HBITMAP gBgBitmap = nullptr;
int gBgW = 0, gBgH = 0, gBgTheme = -1;

void UiRenderBackground(int w, int h)
{
    if (gBgBitmap && gBgW == w && gBgH == h && gBgTheme == gThemeIndex)
    {
        return;
    }

    if (gBgBitmap)
    {
        DeleteObject(gBgBitmap);
    }

    BITMAPINFO info{};

    info.bmiHeader.biSize = sizeof(info.bmiHeader);
    info.bmiHeader.biWidth = w;
    info.bmiHeader.biHeight = -h;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;

    gBgBitmap = CreateDIBSection(nullptr, &info, DIB_RGB_COLORS, &gBgBits, nullptr, 0);
    gBgW = w;
    gBgH = h;
    gBgTheme = gThemeIndex;

    if (!gBgBits)
    {
        return;
    }

    Gdiplus::Bitmap bmp(w, h, w * 4, PixelFormat32bppPARGB, (BYTE*)gBgBits);
    Graphics g(&bmp);

    g.SetCompositingMode(Gdiplus::CompositingModeSourceCopy);

    const UiTheme& t = Th();

    if (t.glass)
    {
        // матовый слой: на тёмных обоях иначе не прочитать шапку
        g.Clear(Color(120, 255, 255, 255));
        return;
    }

    Gdiplus::LinearGradientBrush back(PointF(0, 0), PointF(0, (REAL)std::max(h, 1)), Col(t.bgTop), Col(t.bgBottom));

    g.FillRectangle(&back, 0, 0, w, h);
    g.SetCompositingMode(Gdiplus::CompositingModeSourceOver);
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);

    auto glow = [&](float cx, float cy, float rx, float ry, uint32_t color)
    {
        GraphicsPath p;
        p.AddEllipse(cx - rx, cy - ry, rx * 2, ry * 2);
        Gdiplus::PathGradientBrush b(&p);
        Color center = Col(color), edge(0, center.GetR(), center.GetG(), center.GetB());
        INT count = 1;
        b.SetCenterColor(center);
        b.SetSurroundColors(&edge, &count);
        g.FillPath(&b, &p);
    };

    glow(w * 0.12f, h * 0.05f, w * 0.55f, h * 0.7f, t.glowA);
    glow(w * 0.95f, h * 0.9f, w * 0.6f, h * 0.75f, t.glowB);

    // строки развёртки: своё лицо темы «Терминал»
    if (t.scan)
    {
        SolidBrush line(Color(38, 0, 0, 0));

        for (int y = 0; y < h; y += 3)
        {
            g.FillRectangle(&line, 0, y, w, 1);
        }
    }
}

// ------------------------------------------------------------
// Геометрия карточек
// ------------------------------------------------------------

const float HeaderH = 74, CardW = 244, CardGap = 16, DockH = 118;

// вид и порядок: сохраняются между запусками
int gViewList = 0;      // 0 карточки, 1 список
int gSortMode = 0;      // 0 имя, 1 дата, 2 размер диска, 3 память, 4 система

float CardHNow() { return gViewList ? 74.0f : 148.0f; }
#define CardH CardHNow()

int UiColumns(int width)
{
    if (gViewList)
    {
        return 1;
    }

    float area = width - Sc(24) * 2;

    return std::max(1, (int)((area + Sc(CardGap)) / (Sc(CardW) + Sc(CardGap))));
}

fs::path UiDiskPath(const VmItem& vm)
{
    fs::path disk(ToWide(vm.config.hdd));

    return disk.is_relative() ? fs::path(vm.folder) / disk : disk;
}

void UiSortVms()
{
    std::error_code ec;

    auto date = [&](const VmItem& vm) { return fs::last_write_time(fs::path(vm.folder) / L"vm.cfg", ec).time_since_epoch().count(); };
    auto size = [&](const VmItem& vm) { return vm.config.hdd.empty() ? (uintmax_t)0 : fs::file_size(UiDiskPath(vm), ec) == (uintmax_t)-1 ? (uintmax_t)0 : fs::file_size(UiDiskPath(vm), ec); };
    auto name = [](const VmItem& vm) { return UiLower(ToWide(vm.config.name)); };
    auto os = [](const VmItem& vm) { return std::wstring(UiLookOf(vm.config).title); };

    std::stable_sort(gVms.begin(), gVms.end(), [&](const VmItem& a, const VmItem& b)
        {
            switch (gSortMode)
            {
            case 1: return date(a) > date(b);
            case 2: return size(a) > size(b);
            case 3: return a.config.ramMb > b.config.ramMb;
            case 4: return os(a) < os(b);
            default: return name(a) < name(b);
            }
        });
}

void UiLayout(int width, float bottom)
{
    float area = width - Sc(24) * 2;
    int columns = UiColumns(width);
    float cardW = (area - Sc(CardGap) * (columns - 1)) / columns;

    if (gCards.size() != gVms.size())
    {
        gCards.resize(gVms.size());
    }

    for (size_t i = 0; i < gCards.size(); i++)
    {
        gCards[i].x = Sc(24) + (cardW + Sc(CardGap)) * (i % columns);
        gCards[i].y = Sc(HeaderH) + Sc(8) + (Sc(CardH) + Sc(CardGap)) * (i / columns);
    }

    int rows = (int)((gCards.size() + columns - 1) / columns);

    gContentHeight = rows * (Sc(CardH) + Sc(CardGap)) + Sc(HeaderH) + Sc(16);

    float maxScroll = std::max(0.0f, gContentHeight - bottom);

    gScrollTarget = std::clamp(gScrollTarget, 0.0f, maxScroll);
}

float UiCardWidth(int width)
{
    float area = width - Sc(24) * 2;
    int columns = UiColumns(width);
    return (area - Sc(CardGap) * (columns - 1)) / columns;
}

int UiCardAt(int x, int y, int width)
{
    float cw = UiCardWidth(width);

    for (size_t i = 0; i < gCards.size(); i++)
    {
        float cy = gCards[i].y - gScroll;

        if (x >= gCards[i].x && x < gCards[i].x + cw && y >= cy && y < cy + Sc(CardH))
        {
            return (int)i;
        }
    }

    return -1;
}

std::wstring UiStateText(int state)
{
    return state == 2 ? Tx(L"Running", L"Работает", L"Працює") : state == 1 ? Tx(L"Paused", L"Пауза", L"Пауза") : Tx(L"Powered off", L"Выключена", L"Вимкнена");
}

std::wstring UiFileName(const std::string& path)
{
    std::wstring w = ToWide(path);
    size_t slash = w.find_last_of(L"\\/");
    return slash == std::wstring::npos ? w : w.substr(slash + 1);
}

std::wstring UiMemory(unsigned int mb)
{
    wchar_t b[32];

    if (mb >= 1024 && mb % 1024 == 0) swprintf_s(b, L"%u %s", mb / 1024, Tx(L"GB", L"ГБ"));
    else if (mb >= 1024) swprintf_s(b, L"%.1f %s", mb / 1024.0, Tx(L"GB", L"ГБ"));
    else swprintf_s(b, L"%u %s", mb, Tx(L"MB", L"МБ"));

    return b;
}

// плитка системы
void DrawTile(Graphics& g, const OsLook& look, float x, float y, float size)
{
    float r = std::min(Sc(14.0f), (float)Th().radius * gScale);

    if (look.icon)
    {
        FillRound(g, x, y, size, size, r, look.color);
        DrawOsIcon(g, look.icon, x, y, size);
    }
    else
    {
        FillAccent(g, x, y, size, size, r, 0.22f);
        DrawCube(g, x + size * 0.18f, y + size * 0.16f, size * 0.64f);
    }
}

// ------------------------------------------------------------
// Кадр
// ------------------------------------------------------------

void UiPaintFrame(Graphics& g, int w, int h)
{
    const UiTheme& t = Th();

    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    g.SetTextRenderingHint(t.glass ? Gdiplus::TextRenderingHintAntiAlias : Gdiplus::TextRenderingHintClearTypeGridFit);
    g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);

    float dockH = Sc(DockH) * EaseOut(gDock);
    float listBottom = h - dockH;

    UiLayout(w, listBottom);

    // карточки
    int selected = SelectedVm();
    float cw = UiCardWidth(w);

    g.SetClip(RectF(0, Sc(HeaderH) - 2, (REAL)w, listBottom - Sc(HeaderH) + 2));

    for (size_t i = 0; i < gVms.size() && i < gCards.size(); i++)
    {
        UiCard& c = gCards[i];
        float appear = EaseOut(c.appear);
        float x = c.x;
        float y = c.y - gScroll + (1 - appear) * Sc(26) - c.hover * Sc(3);

        if (y > listBottom || y + Sc(CardH) < Sc(HeaderH) - Sc(10))
        {
            continue;
        }

        const VmItem& vm = gVms[i];
        const OsLook look = UiLookOf(vm.config);
        int state = VmState(vm);
        float r = (float)t.radius * gScale;

        // тень приподнятой карточки
        if (c.hover > 0.01f && !t.glass)
        {
            FillRound(g, x + Sc(2), y + Sc(7), cw - Sc(4), Sc(CardH), r, 0xFF000000, 0.22f * c.hover * appear);
        }

        FillRound(g, x, y, cw, Sc(CardH), r, Mix(t.card, t.cardHover, c.hover), appear);

        if (c.select > 0.01f)
        {
            GraphicsPath border;
            RoundPath(border, x, y, cw, Sc(CardH), r);
            Gdiplus::LinearGradientBrush accent(PointF(x, y), PointF(x + cw, y + Sc(CardH)), Col(t.accentA, c.select), Col(t.accentB, c.select));
            Pen pen(&accent, Sc(2.2f));
            g.DrawPath(&pen, &border);
        }
        else
        {
            StrokeRound(g, x, y, cw, Sc(CardH), r, t.cardStroke, 1, appear);
        }

        float tile = gViewList ? Sc(50) : Sc(58);

        DrawTile(g, look, x + Sc(gViewList ? 12.0f : 16.0f), y + Sc(gViewList ? 12.0f : 16.0f), tile);

        // состояние: точка; у работающей — бьётся
        float dotX = x + cw - Sc(24), dotY = y + (gViewList ? Sc(CardH) / 2 : Sc(22));
        uint32_t dot = state == 2 ? 0xFF3CE08A : state == 1 ? 0xFFFFB84D : Mix(t.dim, t.card, 0.4f);

        if (state == 2)
        {
            float wave = (float)fmod(gPulse, 1.0);
            SolidBrush halo(Col(dot, (1 - wave) * 0.45f));
            float haloR = Sc(5) + wave * Sc(9);

            g.FillEllipse(&halo, dotX - haloR, dotY - haloR, haloR * 2, haloR * 2);
        }

        SolidBrush dotBrush(Col(dot, appear));
        g.FillEllipse(&dotBrush, dotX - Sc(5), dotY - Sc(5), Sc(10), Sc(10));

        float textX = x + Sc(16) + tile + Sc(12);
        float textW = cw - tile - Sc(16) - Sc(12) - Sc(36);

        // список: имя и система слева, сведения в столбик справа
        if (gViewList)
        {
            float info = std::min(cw * 0.45f, Sc(360));

            textW = cw - tile - Sc(60) - info;
            textX = x + Sc(12) + tile + Sc(14);

            Text(g, ToWide(vm.config.name), gUiFonts.bold, t.text, textX, y + Sc(11), textW, Sc(28), Gdiplus::StringAlignmentNear, appear);
            Text(g, std::wstring(look.title) + L"  ·  " + UiStateText(state), gUiFonts.caption, t.dim, textX, y + Sc(38), textW, Sc(22), Gdiplus::StringAlignmentNear, appear);

            std::wstring facts = UiMemory(vm.config.ramMb);

            if (!vm.config.hdd.empty()) facts += L"  ·  " + UiFileName(vm.config.hdd);

            Text(g, facts, gUiFonts.caption, t.dim, x + cw - info - Sc(40), y, info, Sc(CardH), Gdiplus::StringAlignmentFar, appear);
            continue;
        }

        Text(g, ToWide(vm.config.name), gUiFonts.bold, t.text, textX, y + Sc(14), textW, Sc(26), Gdiplus::StringAlignmentNear, appear);
        Text(g, look.title, gUiFonts.caption, Mix(t.accentA, t.accentB, 0.5f), textX, y + Sc(40), textW + Sc(30), Sc(20), Gdiplus::StringAlignmentNear, appear);
        Text(g, UiStateText(state), gUiFonts.caption, t.dim, textX, y + Sc(58), textW + Sc(30), Sc(18), Gdiplus::StringAlignmentNear, appear);

        // метки снизу
        std::wstring chips[2];

        chips[0] = UiMemory(vm.config.ramMb);

        if (!vm.config.hdd.empty()) chips[1] = UiFileName(vm.config.hdd);
        else if (!vm.config.cdrom.empty()) chips[1] = UiFileName(vm.config.cdrom);

        float chipX = x + Sc(16), chipY = y + Sc(CardH) - Sc(40);

        for (const std::wstring& chip : chips)
        {
            if (chip.empty())
            {
                continue;
            }

            float room = x + cw - Sc(16) - chipX;

            if (room < Sc(44))
            {
                break;
            }

            float cwid = std::min(TextWidth(g, chip, gUiFonts.caption) + Sc(18), room);

            FillRound(g, chipX, chipY, cwid, Sc(26), Sc(9.0f) * (t.radius < 4 ? 0.2f : 1.0f), t.text, 0.08f * appear);
            Text(g, chip, gUiFonts.caption, t.dim, chipX + Sc(9), chipY, cwid - Sc(16), Sc(26), Gdiplus::StringAlignmentNear, appear);
            chipX += cwid + Sc(8);
        }
    }

    g.ResetClip();

    // пусто: приветствие
    if (gVms.empty())
    {
        float a = EaseOut(gStartup);
        float size = Sc(110);

        DrawCube(g, w / 2.0f - size / 2, h * 0.28f - (1 - a) * Sc(14), size, a);
        Text(g, Tx(L"Your first machine is one click away", L"Первая машина — в один клик", L"Перша машина — в один клік"), gUiFonts.title, t.text, 0, h * 0.28f + size + Sc(14), (REAL)w, Sc(36), Gdiplus::StringAlignmentCenter, a);
        Text(g, Tx(L"Press “New machine”: Windows, Linux or DOS", L"Нажмите «Новая машина»: Windows, Linux или DOS", L"Натисніть «Нова машина»: Windows, Linux або DOS"), gUiFonts.body, t.dim, 0, h * 0.28f + size + Sc(52), (REAL)w, Sc(26), Gdiplus::StringAlignmentCenter, a);
    }

    // шапка
    if (!t.glass)
    {
        Gdiplus::LinearGradientBrush fade(PointF(0, Sc(HeaderH) - Sc(10)), PointF(0, Sc(HeaderH) + Sc(14)), Col(t.bgTop), Col(t.bgTop, 0));
        g.FillRectangle(&fade, 0.0f, Sc(HeaderH) - Sc(10), (REAL)w, Sc(24));
    }

    SolidBrush headerFill(Col(t.bgTop, t.glass ? 0.0f : 1.0f));
    if (!t.glass) g.FillRectangle(&headerFill, 0.0f, 0.0f, (REAL)w, Sc(HeaderH) - Sc(10));

    DrawCube(g, Sc(24), Sc(16), Sc(40));
    Text(g, L"Dimobox", gUiFonts.brand, t.text, Sc(74), Sc(10), Sc(200), Sc(36));
    Text(g, Tx(L"your machines, your way", L"твои машины, по-твоему", L"твої машини, по-твоєму"), gUiFonts.caption, t.dim, Sc(75), Sc(42), Sc(240), Sc(18));

    // кнопки шапки справа налево
    float bx = (float)w - Sc(24);
    float bh = Sc(42);
    float by = Sc(16);

    auto ghost = [&](RECT& rc, float hover, const std::wstring& label, float width)
    {
        bx -= width;
        rc = { (LONG)bx, (LONG)by, (LONG)(bx + width), (LONG)(by + bh) };
        FillRound(g, bx, by, width, bh, std::min(Sc(13), (float)t.radius * gScale), t.text, 0.06f + 0.10f * hover);
        Text(g, label, gUiFonts.body, t.text, bx, by, width, bh, Gdiplus::StringAlignmentCenter);
        bx -= Sc(10);
    };

    ghost(gMenuRc, gMenuHover, Tx(L"Menu", L"Меню"), Sc(78));
    ghost(gThemeRc, gThemeHover, Tx(L"Theme", L"Тема"), Sc(78));
    ghost(gViewRc, gViewHover, Tx(L"View", L"Вид"), Sc(66));

    // главная кнопка
    {
        std::wstring label = Tx(L"New machine", L"Новая машина", L"Нова машина");
        float width = TextWidth(g, label, gUiFonts.bold) + Sc(60);

        bx -= width;
        gNewRc = { (LONG)bx, (LONG)by, (LONG)(bx + width), (LONG)(by + bh) };

        if (gNewHover > 0.01f && !t.glass)
        {
            FillAccent(g, bx - Sc(3), by - Sc(3), width + Sc(6), bh + Sc(6), Sc(16), 0.28f * gNewHover);
        }

        FillAccent(g, bx, by, width, bh, std::min(Sc(13), (float)t.radius * gScale));
        DrawActionIcon(g, IdNew, bx + Sc(13), by + Sc(10), Sc(22), t.onAccent, 1);
        Text(g, label, gUiFonts.bold, t.onAccent, bx + Sc(38), by, width - Sc(44), bh);
    }

    // полоса прокрутки
    if (gContentHeight > listBottom)
    {
        float track = listBottom - Sc(HeaderH) - Sc(12);
        float view = listBottom - Sc(HeaderH);
        float thumb = std::max(Sc(36), track * view / (gContentHeight - Sc(HeaderH)));
        float maxScroll = std::max(1.0f, gContentHeight - listBottom);
        float ty = Sc(HeaderH) + (track - thumb) * (gScroll / maxScroll);

        FillRound(g, (float)w - Sc(9), ty, Sc(5), thumb, Sc(3), t.text, 0.22f);
    }

    // панель выбранной машины
    if (dockH > 1 && selected >= 0 && selected < (int)gVms.size())
    {
        const VmItem& vm = gVms[selected];
        const OsLook look = UiLookOf(vm.config);
        int state = VmState(vm);
        float dy = (float)h - dockH + Sc(6);
        float margin = Sc(16);
        float r = (float)t.radius * gScale + Sc(4);

        FillRound(g, margin, dy, w - margin * 2, Sc(DockH) - Sc(16), r, t.dock);
        StrokeRound(g, margin, dy, w - margin * 2, Sc(DockH) - Sc(16), r, t.cardStroke, 1);

        float tile = Sc(62);

        DrawTile(g, look, margin + Sc(16), dy + Sc(20), tile);

        float infoX = margin + Sc(16) + tile + Sc(14);

        // кнопки считаются первыми: остальное место — под сведения
        int count = (int)(sizeof(gDockButtons) / sizeof(gDockButtons[0]));
        float cell = Sc(78);
        float startW = Sc(150);
        float buttonsW = startW + cell * (count - 1) + Sc(6) * (count - 1);
        float infoW = w - margin * 2 - Sc(16) - tile - Sc(14) - buttonsW - Sc(32);
        bool wide = infoW > Sc(110);

        if (!wide)
        {
            cell = (w - margin * 2 - Sc(32) - startW - Sc(6) * (count - 1)) / (count - 1);
            cell = std::max(cell, Sc(40));
            infoW = 0;
        }

        if (infoW > 0)
        {
            std::wstring line = UiMemory(vm.config.ramMb);

            if (!vm.config.hdd.empty()) line += L"  ·  " + UiFileName(vm.config.hdd);
            if (!vm.config.cdrom.empty()) line += L"  ·  " + UiFileName(vm.config.cdrom);

            Text(g, ToWide(vm.config.name), gUiFonts.title, t.text, infoX, dy + Sc(16), infoW, Sc(32));
            Text(g, std::wstring(look.title) + L"  ·  " + UiStateText(state), gUiFonts.body, t.dim, infoX, dy + Sc(46), infoW, Sc(22));
            Text(g, line, gUiFonts.caption, t.dim, infoX, dy + Sc(68), infoW, Sc(20));
        }

        float px = (float)w - margin - Sc(16) - (wide ? buttonsW : (startW + cell * (count - 1) + Sc(6) * (count - 1)));
        float py = dy + Sc(16);
        float ph = Sc(DockH) - Sc(48);

        for (UiButton& b : gDockButtons)
        {
            HWND legacy = GetDlgItem(gMain, b.id);
            bool enabled = legacy && IsWindowEnabled(legacy);
            bool primary = b.id == IdStart;
            float bw = primary ? startW : cell;

            b.rc = { (LONG)px, (LONG)py, (LONG)(px + bw), (LONG)(py + ph) };

            float radius = std::min(Sc(14), (float)t.radius * gScale);

            if (primary && enabled)
            {
                FillAccent(g, px, py, bw, ph, radius);
                DrawActionIcon(g, b.id, px + Sc(14), py + ph / 2 - Sc(13), Sc(26), t.onAccent, 1);
                Text(g, Tx(b.en, b.ru, b.uk), gUiFonts.bold, t.onAccent, px + Sc(42), py, bw - Sc(46), ph);
            }
            else
            {
                float alpha = enabled ? 1.0f : 0.32f;

                FillRound(g, px, py, bw, ph, radius, t.text, (0.05f + 0.11f * b.hover) * (enabled ? 1 : 0.5f));
                DrawActionIcon(g, b.id, px + bw / 2 - Sc(11), py + Sc(10), Sc(22), b.id == IdDelete && enabled ? 0xFFFF5F6D : t.text, alpha);
                Text(g, Tx(b.en, b.ru, b.uk), gUiFonts.caption, t.text, px, py + ph - Sc(26), bw, Sc(20), Gdiplus::StringAlignmentCenter, alpha);
            }

            px += bw + Sc(6);
        }
    }
    else
    {
        for (UiButton& b : gDockButtons)
        {
            b.rc = {};
        }
    }
}

// ------------------------------------------------------------
// Вывод и анимация
// ------------------------------------------------------------

void UiPaint(HWND hwnd)
{
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(hwnd, &ps);
    RECT r;

    GetClientRect(hwnd, &r);

    int w = std::max(1L, r.right), h = std::max(1L, r.bottom);

    UiRenderBackground(w, h);

    BITMAPINFO info{};

    info.bmiHeader.biSize = sizeof(info.bmiHeader);
    info.bmiHeader.biWidth = w;
    info.bmiHeader.biHeight = -h;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    HDC mem = CreateCompatibleDC(dc);
    HBITMAP dib = CreateDIBSection(dc, &info, DIB_RGB_COLORS, &bits, nullptr, 0);

    if (bits && gBgBits)
    {
        HGDIOBJ old = SelectObject(mem, dib);

        memcpy(bits, gBgBits, (size_t)w * h * 4);

        {
            Gdiplus::Bitmap bmp(w, h, w * 4, PixelFormat32bppPARGB, (BYTE*)bits);
            Graphics g(&bmp);

            UiPaintFrame(g, w, h);
        }

        BitBlt(dc, 0, 0, w, h, mem, 0, 0, SRCCOPY);
        SelectObject(mem, old);
    }

    if (dib) DeleteObject(dib);
    DeleteDC(mem);
    EndPaint(hwnd, &ps);
}

bool UiAnyRunning()
{
    return !gRunning.empty();
}

void UiWake(HWND hwnd)
{
    if (!gTimerOn)
    {
        gTimerOn = true;
        gLastTick = GetTickCount();
        SetTimer(hwnd, UiTimer, 16, nullptr);
    }

    InvalidateRect(hwnd, nullptr, FALSE);
}

void Approach(float& value, float target, float dt, float speed, bool& busy)
{
    float next = value + (target - value) * std::min(1.0f, dt * speed);

    if (fabs(next - target) < 0.004f)
    {
        next = target;
    }

    if (next != value)
    {
        busy = true;
    }

    value = next;
}

void UiTick(HWND hwnd)
{
    DWORD now = GetTickCount();
    float dt = std::min(0.05f, (now - gLastTick) / 1000.0f);

    gLastTick = now;

    if (dt <= 0)
    {
        dt = 0.016f;
    }

    bool busy = false;
    int selected = SelectedVm();

    Approach(gDock, selected >= 0 ? 1.0f : 0.0f, dt, 11, busy);
    Approach(gScroll, gScrollTarget, dt, 14, busy);

    if (gStartup < 1)
    {
        gStartup = std::min(1.0f, gStartup + dt * 1.6f);
        busy = true;
    }

    for (size_t i = 0; i < gCards.size(); i++)
    {
        UiCard& c = gCards[i];

        Approach(c.hover, (int)i == gHoverCard ? 1.0f : 0.0f, dt, 14, busy);
        Approach(c.select, (int)i == selected ? 1.0f : 0.0f, dt, 14, busy);

        // карточки появляются волной
        float due = gStartup * 2.4f - (float)i * 0.09f;

        if (c.appear < 1 && due > 0)
        {
            c.appear = std::min(1.0f, c.appear + dt * 3.2f);
            busy = true;
        }
        else if (c.appear < 1)
        {
            busy = true;
        }
    }

    for (UiButton& b : gDockButtons)
    {
        Approach(b.hover, gHoverId == b.id ? 1.0f : 0.0f, dt, 16, busy);
    }

    Approach(gNewHover, gHoverId == IdNew ? 1.0f : 0.0f, dt, 16, busy);
    Approach(gMenuHover, gHoverId == 1 ? 1.0f : 0.0f, dt, 16, busy);
    Approach(gThemeHover, gHoverId == 2 ? 1.0f : 0.0f, dt, 16, busy);
    Approach(gViewHover, gHoverId == 3 ? 1.0f : 0.0f, dt, 16, busy);

    if (UiAnyRunning())
    {
        gPulse += dt * 0.7f;
        busy = true;
    }

    InvalidateRect(hwnd, nullptr, FALSE);

    if (!busy)
    {
        KillTimer(hwnd, UiTimer);
        gTimerOn = false;
    }
}

// ------------------------------------------------------------
// Действия
// ------------------------------------------------------------

void UiSaveTheme()
{
    HKEY key;

    if (RegCreateKeyW(HKEY_CURRENT_USER, L"Software\\Dimobox", &key) == ERROR_SUCCESS)
    {
        RegSetValueExW(key, L"ManagerTheme", 0, REG_SZ, (const BYTE*)Th().id, (DWORD)((wcslen(Th().id) + 1) * 2));
        RegCloseKey(key);
    }
}

void UiSetTheme(HWND hwnd, int index)
{
    gThemeIndex = std::clamp(index, 0, gThemeCount - 1);

    UiMakeFonts();
    UiApplyGlass(hwnd);
    gBgTheme = -1;
    UiSaveTheme();
    UiWake(hwnd);
}

void UiInit(HWND hwnd)
{
    HDC dc = GetDC(hwnd);

    gScale = GetDeviceCaps(dc, LOGPIXELSX) / 96.0f;
    ReleaseDC(hwnd, dc);

    // версия настоящая: GetVersion без манифеста врёт
    typedef LONG(WINAPI* RtlVersionFn)(OSVERSIONINFOW*);
    RtlVersionFn rtlVersion = (RtlVersionFn)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion");
    OSVERSIONINFOW version{};

    version.dwOSVersionInfoSize = sizeof(version);

    if (rtlVersion)
    {
        rtlVersion(&version);
    }

    gAeroEra = version.dwMajorVersion == 6 && version.dwMinorVersion <= 1;

    // тема: сохранённая; иначе на Vista и 7 со стеклом — стекло
    int theme = -1;
    wchar_t saved[32] = {};
    DWORD size = sizeof(saved);

    HKEY key = nullptr;
    bool haveSaved = false;

    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Dimobox", 0, KEY_READ, &key) == ERROR_SUCCESS)
    {
        haveSaved = RegQueryValueExW(key, L"ManagerTheme", nullptr, nullptr, (BYTE*)saved, &size) == ERROR_SUCCESS;

        DWORD number = 0, numberSize = 4;

        if (RegQueryValueExW(key, L"ManagerView", nullptr, nullptr, (BYTE*)&number, &numberSize) == ERROR_SUCCESS) gViewList = number ? 1 : 0;
        numberSize = 4;
        if (RegQueryValueExW(key, L"ManagerSort", nullptr, nullptr, (BYTE*)&number, &numberSize) == ERROR_SUCCESS) gSortMode = std::clamp((int)number, 0, 4);
        RegCloseKey(key);
    }

    if (haveSaved)
    {
        for (int i = 0; i < gThemeCount; i++)
        {
            if (wcscmp(gThemes[i].id, saved) == 0) theme = i;
        }
    }

    if (theme < 0)
    {
        for (int i = 0; i < gThemeCount; i++)
        {
            if (gAeroEra && UiCompositionOn() && gThemes[i].glass) theme = i;
        }

        if (theme < 0) theme = 0;
    }

    // стекло без композиции не работает
    if (gThemes[theme].glass && !UiCompositionOn())
    {
        theme = 0;
    }

    gThemeIndex = theme;
    UiMakeFonts();
    UiApplyGlass(hwnd);
    UiSortVms();
    RefreshList();
    UiWake(hwnd);
}

void UiThemeMenu(HWND hwnd)
{
    HMENU menu = CreatePopupMenu();
    bool glass = UiCompositionOn();

    for (int i = 0; i < gThemeCount; i++)
    {
        UINT flags = MF_STRING | (i == gThemeIndex ? MF_CHECKED : 0) | (gThemes[i].glass && !glass ? MF_GRAYED : 0);

        AppendMenuW(menu, flags, 1000 + i, Tx(gThemes[i].titleEn, gThemes[i].titleRu));
    }

    POINT p{ gThemeRc.left, gThemeRc.bottom };

    ClientToScreen(hwnd, &p);

    int chosen = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, p.x, p.y, 0, hwnd, nullptr);

    DestroyMenu(menu);

    if (chosen >= 1000)
    {
        UiSetTheme(hwnd, chosen - 1000);
    }
}

void UiViewMenu(HWND hwnd)
{
    HMENU menu = CreatePopupMenu();

    AppendMenuW(menu, MF_STRING | (gViewList == 0 ? MF_CHECKED : 0), 1100, Tx(L"Cards", L"Карточки", L"Картки"));
    AppendMenuW(menu, MF_STRING | (gViewList == 1 ? MF_CHECKED : 0), 1101, Tx(L"List", L"Список", L"Список"));
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);

    const wchar_t* sorts[5] =
    {
        Tx(L"Sort by name", L"По имени", L"За назвою"), Tx(L"Sort by date", L"По дате", L"За датою"),
        Tx(L"Sort by disk size", L"По размеру диска", L"За розміром диска"), Tx(L"Sort by memory", L"По памяти", L"За пам'яттю"),
        Tx(L"Sort by system", L"По системе", L"За системою")
    };

    for (int i = 0; i < 5; i++)
    {
        AppendMenuW(menu, MF_STRING | (gSortMode == i ? MF_CHECKED : 0), 1110 + i, sorts[i]);
    }

    POINT p{ gViewRc.left, gViewRc.bottom };

    ClientToScreen(hwnd, &p);

    int chosen = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, p.x, p.y, 0, hwnd, nullptr);

    DestroyMenu(menu);

    if (!chosen)
    {
        return;
    }

    if (chosen >= 1110)
    {
        gSortMode = chosen - 1110;
    }
    else
    {
        gViewList = chosen - 1100;
    }

    // выбор остаётся на той же машине, карточки появляются волной заново
    int selected = SelectedVm();
    std::wstring keep = selected >= 0 && selected < (int)gVms.size() ? fs::path(gVms[selected].folder).wstring() : L"";

    UiSortVms();
    RefreshList();

    for (size_t i = 0; i < gVms.size(); i++)
    {
        if (fs::path(gVms[i].folder).wstring() == keep)
        {
            SendMessageW(gList, LB_SETCURSEL, (WPARAM)i, 0);
        }
    }

    UpdateDetails();

    for (UiCard& c : gCards)
    {
        c.appear = 0;
    }

    gStartup = 0;
    gScrollTarget = 0;

    HKEY key;

    if (RegCreateKeyW(HKEY_CURRENT_USER, L"Software\\Dimobox", &key) == ERROR_SUCCESS)
    {
        DWORD v = (DWORD)gViewList;
        DWORD o = (DWORD)gSortMode;

        RegSetValueExW(key, L"ManagerView", 0, REG_DWORD, (const BYTE*)&v, 4);
        RegSetValueExW(key, L"ManagerSort", 0, REG_DWORD, (const BYTE*)&o, 4);
        RegCloseKey(key);
    }

    UiWake(hwnd);
}

void UiMainMenu(HWND hwnd)
{
    HMENU bar = BuildMenu();
    HMENU menu = CreatePopupMenu();

    // пункты бывшей строки меню — подменю одной кнопки
    int count = GetMenuItemCount(bar);

    for (int i = 0; i < count; i++)
    {
        wchar_t title[128] = {};

        GetMenuStringW(bar, i, title, 128, MF_BYPOSITION);
        AppendMenuW(menu, MF_POPUP | MF_STRING, (UINT_PTR)GetSubMenu(bar, i), title);
    }

    POINT p{ gMenuRc.left, gMenuRc.bottom };

    ClientToScreen(hwnd, &p);

    int chosen = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, p.x, p.y, 0, hwnd, nullptr);

    if (chosen)
    {
        PostMessageW(hwnd, WM_COMMAND, chosen, 0);
    }

    // подменю принадлежат bar: снять их из menu перед удалением
    while (GetMenuItemCount(menu) > 0)
    {
        RemoveMenu(menu, 0, MF_BYPOSITION);
    }

    DestroyMenu(menu);
    DestroyMenu(bar);
}

void UiSelect(HWND hwnd, int index)
{
    SendMessageW(gList, LB_SETCURSEL, index, 0);
    UpdateDetails();
    UiWake(hwnd);
}

int UiHitId(int x, int y, const RECT& client)
{
    POINT p{ x, y };

    if (PtInRect(&gNewRc, p)) return IdNew;
    if (PtInRect(&gMenuRc, p)) return 1;
    if (PtInRect(&gThemeRc, p)) return 2;
    if (PtInRect(&gViewRc, p)) return 3;

    for (const UiButton& b : gDockButtons)
    {
        if (PtInRect(&b.rc, p)) return b.id;
    }

    return 0;
}

void UiMouseMove(HWND hwnd, int x, int y)
{
    TRACKMOUSEEVENT track{ sizeof(track), TME_LEAVE, hwnd, 0 };

    TrackMouseEvent(&track);

    RECT client;

    GetClientRect(hwnd, &client);

    int id = UiHitId(x, y, client);
    float dockTop = client.bottom - Sc(DockH) * EaseOut(gDock);
    int card = id == 0 && y < dockTop && y > Sc(HeaderH) - Sc(4) ? UiCardAt(x, y, client.right) : -1;

    if (id != gHoverId || card != gHoverCard)
    {
        gHoverId = id;
        gHoverCard = card;
        UiWake(hwnd);
    }
}

void UiMouseLeave(HWND hwnd)
{
    gHoverId = 0;
    gHoverCard = -1;
    UiWake(hwnd);
}

void UiClick(HWND hwnd, int x, int y, bool twice)
{
    RECT client;

    GetClientRect(hwnd, &client);
    SetFocus(hwnd);

    int id = UiHitId(x, y, client);

    if (id == 1) { UiMainMenu(hwnd); return; }
    if (id == 2) { UiThemeMenu(hwnd); return; }
    if (id == 3) { UiViewMenu(hwnd); return; }

    if (id != 0)
    {
        HWND legacy = id == IdNew ? nullptr : GetDlgItem(hwnd, id);

        if (id == IdNew || (legacy && IsWindowEnabled(legacy)))
        {
            Command(hwnd, id);
            UiWake(hwnd);
        }

        return;
    }

    float dockTop = client.bottom - Sc(DockH) * EaseOut(gDock);

    if (y >= dockTop)
    {
        return;
    }

    int card = y > Sc(HeaderH) - Sc(4) ? UiCardAt(x, y, client.right) : -1;

    if (card >= 0)
    {
        UiSelect(hwnd, card);

        if (twice)
        {
            HWND start = GetDlgItem(hwnd, IdStart);

            if (start && IsWindowEnabled(start))
            {
                Command(hwnd, IdStart);
            }
        }
    }
    else
    {
        UiSelect(hwnd, -1);
    }
}

void UiContext(HWND hwnd, int x, int y)
{
    RECT client;

    GetClientRect(hwnd, &client);

    int card = UiCardAt(x, y, client.right);

    if (card < 0)
    {
        return;
    }

    UiSelect(hwnd, card);

    HMENU menu = CreatePopupMenu();

    for (const UiButton& b : gDockButtons)
    {
        HWND legacy = GetDlgItem(hwnd, b.id);

        AppendMenuW(menu, MF_STRING | (legacy && IsWindowEnabled(legacy) ? 0 : MF_GRAYED), b.id, Tx(b.en, b.ru, b.uk));
    }

    POINT p{ x, y };

    ClientToScreen(hwnd, &p);

    int chosen = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, p.x, p.y, 0, hwnd, nullptr);

    DestroyMenu(menu);

    if (chosen)
    {
        Command(hwnd, chosen);
        UiWake(hwnd);
    }
}

void UiKey(HWND hwnd, WPARAM key)
{
    int selected = SelectedVm();
    int count = (int)gVms.size();
    RECT client;

    GetClientRect(hwnd, &client);

    int columns = UiColumns(client.right);
    int next = selected;

    switch (key)
    {
    case VK_RIGHT: next = selected + 1; break;
    case VK_LEFT: next = selected - 1; break;
    case VK_DOWN: next = selected + columns; break;
    case VK_UP: next = selected - columns; break;
    case VK_RETURN: Command(hwnd, IdStart); return;
    case VK_DELETE: Command(hwnd, IdDelete); return;
    default: return;
    }

    if (count > 0 && next >= 0 && next < count)
    {
        UiSelect(hwnd, next);

        // выбранная карточка — в видимой области
        if (next < (int)gCards.size())
        {
            float bottom = client.bottom - Sc(DockH);
            float top = gCards[next].y;

            if (top - gScrollTarget < Sc(HeaderH)) gScrollTarget = top - Sc(HeaderH) - Sc(8);
            if (top + Sc(CardH) - gScrollTarget > bottom) gScrollTarget = top + Sc(CardH) - bottom + Sc(8);
        }
    }
}

// ------------------------------------------------------------
// Форма настроек
// ------------------------------------------------------------

uint32_t UiFormBg()
{
    const UiTheme& t = Th();

    return t.glass ? 0xFFF6FAFF : 0xFF000000 | Mix(t.bgTop, t.card, 0.55f);
}

uint32_t UiFormField()
{
    return Mix(UiFormBg(), Th().text, UiIsDark() ? 0.09f : 0.0f) | 0xFF000000;
}

COLORREF UiRef(uint32_t c)
{
    return RGB((c >> 16) & 255, (c >> 8) & 255, c & 255);
}

LRESULT UiFormColor(HDC dc, bool field)
{
    static HBRUSH brushes[2][8];
    int theme = gThemeIndex & 7;
    uint32_t color = field ? UiFormField() : UiFormBg();

    if (!brushes[field][theme])
    {
        brushes[field][theme] = CreateSolidBrush(UiRef(color));
    }

    SetTextColor(dc, UiRef(Th().text));
    SetBkColor(dc, UiRef(color));

    return (LRESULT)brushes[field][theme];
}

void UiFormSetup(HWND form)
{
    UiTitleBar(form);

    // Windows 7: полоса разделов — настоящее стекло
    if (Th().glass && gAeroEra && UiCompositionOn())
    {
        HMODULE dwm = LoadLibraryW(L"dwmapi.dll");
        typedef HRESULT(WINAPI* ExtendFn)(HWND, const UiMargins*);
        ExtendFn extend = dwm ? (ExtendFn)GetProcAddress(dwm, "DwmExtendFrameIntoClientArea") : nullptr;
        UiMargins margins{ (int)(FormRail * gScale), 0, 0, 0 };

        if (extend)
        {
            extend(form, &margins);
        }
    }

    if (!UiIsDark())
    {
        return;
    }

    // в тёмных темах стандартный вид даёт чёрный текст на тёмном: флажки — без стиля, списки — тёмные
    EnumChildWindows(form, [](HWND child, LPARAM) -> BOOL
        {
            wchar_t cls[32] = {};

            GetClassNameW(child, cls, 32);

            if (lstrcmpiW(cls, L"Button") == 0 && (GetWindowLongW(child, GWL_STYLE) & BS_TYPEMASK) != BS_OWNERDRAW)
            {
                SetWindowTheme(child, L"", L"");
            }
            else if (lstrcmpiW(cls, L"ComboBox") == 0)
            {
                SetWindowTheme(child, L"DarkMode_CFD", nullptr);
            }

            return TRUE;
        }, 0);
}

const float RailTop = 92, RailItem = 46;

int UiFormRailHit(int x, int y)
{
    if (x >= Sc(FormRail) || y < Sc(RailTop))
    {
        return -1;
    }

    int page = (int)((y - Sc(RailTop)) / Sc(RailItem));

    return page < 5 ? page : -1;
}

void UiFormPaint(HWND form, int page, float pill, const std::wstring& title)
{
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(form, &ps);
    RECT r;

    GetClientRect(form, &r);

    BITMAPINFO info{};

    info.bmiHeader.biSize = sizeof(info.bmiHeader);
    info.bmiHeader.biWidth = r.right;
    info.bmiHeader.biHeight = -r.bottom;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    HDC mem = CreateCompatibleDC(dc);
    HBITMAP dib = CreateDIBSection(dc, &info, DIB_RGB_COLORS, &bits, nullptr, 0);

    if (bits)
    {
        HGDIOBJ old = SelectObject(mem, dib);
        const UiTheme& t = Th();
        bool glassRail = t.glass && gAeroEra && UiCompositionOn();

        {
            Gdiplus::Bitmap bmp(r.right, r.bottom, r.right * 4, PixelFormat32bppPARGB, (BYTE*)bits);
            Graphics g(&bmp);
            float rail = Sc(FormRail);

            g.Clear(Col(UiFormBg()));
            g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
            g.SetTextRenderingHint(glassRail ? Gdiplus::TextRenderingHintAntiAlias : Gdiplus::TextRenderingHintClearTypeGridFit);

            if (glassRail)
            {
                g.SetCompositingMode(Gdiplus::CompositingModeSourceCopy);

                SolidBrush clear(Color(0, 0, 0, 0));

                g.FillRectangle(&clear, 0.0f, 0.0f, rail, (REAL)r.bottom);
                g.SetCompositingMode(Gdiplus::CompositingModeSourceOver);
            }
            else if (t.glass)
            {
                Gdiplus::LinearGradientBrush back(PointF(0, 0), PointF(0, (REAL)r.bottom), Col(t.accentA, 0.20f), Col(t.accentB, 0.20f));

                g.FillRectangle(&back, 0.0f, 0.0f, rail, (REAL)r.bottom);
            }
            else
            {
                Gdiplus::LinearGradientBrush back(PointF(0, 0), PointF(0, (REAL)r.bottom), Col(t.bgTop), Col(t.bgBottom));

                g.FillRectangle(&back, 0.0f, 0.0f, rail, (REAL)r.bottom);
            }

            DrawCube(g, Sc(16), Sc(16), Sc(30));
            Text(g, Tx(L"Settings", L"Настройки", L"Налаштування"), gUiFonts.bold, t.text, Sc(52), Sc(14), rail - Sc(56), Sc(34));
            Text(g, title, gUiFonts.caption, t.dim, Sc(16), Sc(52), rail - Sc(26), Sc(22));

            // подсветка раздела плавно переезжает
            float py = Sc(RailTop) + pill * Sc(RailItem);
            float radius = std::min(Sc(11), (float)t.radius * gScale);

            FillAccent(g, Sc(10), py + Sc(3), rail - Sc(20), Sc(RailItem) - Sc(6), radius);

            const wchar_t* names[5] = { L"General", L"System", L"Display", L"Storage", L"BIOS" };

            for (int i = 0; i < 5; i++)
            {
                float closeness = std::clamp(1.0f - fabs(pill - i), 0.0f, 1.0f);

                Text(g, Lang::TrW(names[i]), closeness > 0.5f ? gUiFonts.bold : gUiFonts.body, Mix(t.text, t.onAccent, closeness),
                    Sc(24), Sc(RailTop) + i * Sc(RailItem), rail - Sc(30), Sc(RailItem));
            }

            (void)page;
        }

        BitBlt(dc, 0, 0, r.right, r.bottom, mem, 0, 0, SRCCOPY);
        SelectObject(mem, old);
    }

    if (dib) DeleteObject(dib);
    DeleteDC(mem);
    EndPaint(form, &ps);
}

void UiFormButton(const DRAWITEMSTRUCT* item)
{
    const UiTheme& t = Th();
    RECT r = item->rcItem;
    float w = (float)(r.right - r.left), h = (float)(r.bottom - r.top);
    bool primary = (int)item->CtlID == IdFormOk;
    bool disabled = (item->itemState & ODS_DISABLED) != 0;
    bool down = (item->itemState & ODS_SELECTED) != 0;
    bool focus = (item->itemState & ODS_FOCUS) != 0;
    float radius = std::min(Sc(8), (float)t.radius * gScale);
    wchar_t text[128] = {};

    GetWindowTextW(item->hwndItem, text, 128);

    Gdiplus::Bitmap bmp((INT)w, (INT)h, PixelFormat32bppPARGB);

    {
        Graphics g(&bmp);

        g.Clear(Col(UiFormBg()));
        g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        g.SetTextRenderingHint(Gdiplus::TextRenderingHintClearTypeGridFit);

        if (primary)
        {
            FillAccent(g, 0.5f, 0.5f, w - 1, h - 1, radius, disabled ? 0.4f : down ? 0.8f : 1.0f);
        }
        else
        {
            FillRound(g, 0.5f, 0.5f, w - 1, h - 1, radius, t.text, down ? 0.2f : 0.1f);
        }

        if (focus && !primary)
        {
            StrokeRound(g, 1, 1, w - 2, h - 2, radius, t.accentA, 1.5f);
        }

        Text(g, text, primary ? gUiFonts.bold : gUiFonts.caption, primary ? t.onAccent : t.text, 0, 0, w, h, Gdiplus::StringAlignmentCenter, disabled ? 0.45f : 1.0f);
    }

    Graphics out(item->hDC);

    out.DrawImage(&bmp, (INT)r.left, (INT)r.top);
}
