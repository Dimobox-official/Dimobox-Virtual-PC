#include "PcGuiText.h"

#ifdef _WIN32
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <dwrite.h>
#include <algorithm>
#include <cmath>
#include <mutex>

namespace
{
    template<class T> struct Ref
    {
        T* ptr = nullptr;
        ~Ref() { if (ptr) ptr->Release(); }
        T* operator->() const { return ptr; }
    };
    IDWriteFactory* Factory()
    {
        static std::once_flag once;
        static IDWriteFactory* factory = nullptr;
        std::call_once(once, []
        {
            HMODULE library = LoadLibraryW(L"dwrite.dll");
            if (!library) return;
            using Create = HRESULT(WINAPI*)(DWRITE_FACTORY_TYPE, REFIID, IUnknown**);
            auto create = reinterpret_cast<Create>(GetProcAddress(library, "DWriteCreateFactory"));
            if (create) create(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), reinterpret_cast<IUnknown**>(&factory));
        });
        return factory;
    }
    class TextRenderer final : public IDWriteTextRenderer
    {
    public:
        IDWriteBitmapRenderTarget* target;
        IDWriteRenderingParams* parameters;
        TextRenderer(IDWriteBitmapRenderTarget* t, IDWriteRenderingParams* p) : target(t), parameters(p) {}
        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override
        {
            if (!out) return E_POINTER;
            *out = nullptr;
            if (iid == __uuidof(IUnknown) || iid == __uuidof(IDWriteTextRenderer) || iid == __uuidof(IDWritePixelSnapping))
            { *out = static_cast<IDWriteTextRenderer*>(this); AddRef(); return S_OK; }
            return E_NOINTERFACE;
        }
        ULONG STDMETHODCALLTYPE AddRef() override { return 2; }
        ULONG STDMETHODCALLTYPE Release() override { return 1; }
        HRESULT STDMETHODCALLTYPE IsPixelSnappingDisabled(void*, BOOL* disabled) override { *disabled = FALSE; return S_OK; }
        HRESULT STDMETHODCALLTYPE GetCurrentTransform(void*, DWRITE_MATRIX* matrix) override
        { *matrix = { 1, 0, 0, 1, 0, 0 }; return S_OK; }
        HRESULT STDMETHODCALLTYPE GetPixelsPerDip(void*, FLOAT* value) override { *value = 1; return S_OK; }
        HRESULT STDMETHODCALLTYPE DrawGlyphRun(void*, FLOAT x, FLOAT y, DWRITE_MEASURING_MODE mode,
            const DWRITE_GLYPH_RUN* run, const DWRITE_GLYPH_RUN_DESCRIPTION*, IUnknown*) override
        { return target->DrawGlyphRun(x, y, mode, run, parameters, RGB(255, 255, 255), nullptr); }
        HRESULT STDMETHODCALLTYPE DrawUnderline(void*, FLOAT, FLOAT, const DWRITE_UNDERLINE*, IUnknown*) override { return S_OK; }
        HRESULT STDMETHODCALLTYPE DrawStrikethrough(void*, FLOAT, FLOAT, const DWRITE_STRIKETHROUGH*, IUnknown*) override { return S_OK; }
        HRESULT STDMETHODCALLTYPE DrawInlineObject(void*, FLOAT, FLOAT, IDWriteInlineObject*, BOOL, BOOL, IUnknown*) override { return S_OK; }
    };
}

bool PcGuiText::RenderWindows(const std::string& utf8, PcGuiFont::Style style, int family, Mask& out)
{
    auto* factory = Factory();
    if (!factory) return false;
    int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), (int)utf8.size(), nullptr, 0);
    if (count <= 0) return false;
    std::wstring text((size_t)count, L' ');
    MultiByteToWideChar(CP_UTF8, 0, utf8.data(), (int)utf8.size(), text.data(), count);
    const wchar_t* face = family == 1 ? L"Georgia" : family == 2 || style == PcGuiFont::Style::Mono ? L"Consolas" : L"Segoe UI";
    float size = style == PcGuiFont::Style::Title ? 15.f : style == PcGuiFont::Style::Mono ? 14.f : 13.f;
    Ref<IDWriteTextFormat> format;
    auto weight = style == PcGuiFont::Style::Bold || style == PcGuiFont::Style::Title ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_NORMAL;
    if (FAILED(factory->CreateTextFormat(face, nullptr, weight, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
        size, L"", &format.ptr))) return false;
    format->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    Ref<IDWriteTextLayout> layout;
    if (FAILED(factory->CreateTextLayout(text.data(), (UINT32)text.size(), format.ptr, 32768, 96, &layout.ptr))) return false;
    DWRITE_TEXT_METRICS metrics{};
    if (FAILED(layout->GetMetrics(&metrics))) return false;
    out.advance = std::clamp((int)std::ceil(metrics.widthIncludingTrailingWhitespace), 0, 32768);
    out.width = std::clamp(out.advance + 8, 1, 4096);
    out.height = std::clamp((int)std::ceil(metrics.height) + 4, 1, 96);
    Ref<IDWriteGdiInterop> interop;
    Ref<IDWriteBitmapRenderTarget> target;
    Ref<IDWriteRenderingParams> parameters;
    if (FAILED(factory->GetGdiInterop(&interop.ptr)) ||
        FAILED(interop->CreateBitmapRenderTarget(nullptr, out.width, out.height, &target.ptr))) return false;
    factory->CreateCustomRenderingParams(2.2f, 0, 0, DWRITE_PIXEL_GEOMETRY_FLAT, DWRITE_RENDERING_MODE_NATURAL, &parameters.ptr);
    if (!parameters.ptr && FAILED(factory->CreateRenderingParams(&parameters.ptr))) return false;
    target->SetPixelsPerDip(1);
    HDC dc = target->GetMemoryDC();
    PatBlt(dc, 0, 0, out.width, out.height, BLACKNESS);
    TextRenderer renderer(target.ptr, parameters.ptr);
    if (FAILED(layout->Draw(nullptr, &renderer, 4, 0))) return false;
    DIBSECTION bitmap{};
    if (!GetObjectW(GetCurrentObject(dc, OBJ_BITMAP), sizeof(bitmap), &bitmap) || !bitmap.dsBm.bmBits) return false;
    out.alpha.resize((size_t)out.width * out.height);
    const auto* pixels = static_cast<const uint8_t*>(bitmap.dsBm.bmBits);
    for (int y = 0; y < out.height; y++)
    {
        // Память IDWriteBitmapRenderTarget идёт сверху вниз.
        int sy = y;
        const uint8_t* row = pixels + (size_t)sy * bitmap.dsBm.bmWidthBytes;
        for (int x = 0; x < out.width; x++) out.alpha[(size_t)y * out.width + x] = std::max({ row[x * 4], row[x * 4 + 1], row[x * 4 + 2] });
    }
    return true;
}
#else
bool PcGuiText::RenderWindows(const std::string&, PcGuiFont::Style, int, Mask&) { return false; }
#endif
