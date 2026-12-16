#include "PcSvga3d.h"
#include "PcMachine.h"
#include "PcVmsvga.h"
#include "PcFrontend.h"
#include <algorithm>
#include <chrono>
#include <cstring>
#include <cstdio>
#include "PcBios.h"
#if defined(DIMOBOX_ANDROID)
#include "AndroidPresentMeter.h"
#endif


namespace
{
    enum : uint32_t
    {
        CmdSurfaceDefine = 1040, CmdSurfaceDestroy = 1041, CmdSurfaceCopy = 1042, CmdSurfaceDma = 1044,
        CmdContextDefine = 1045, CmdContextDestroy = 1046, CmdSetRenderTarget = 1050, CmdClear = 1057,
        CmdPresent = 1058, CmdDrawPrimitives = 1063, CmdPresentReadback = 1068, CmdBlitSurfaceToScreen = 1069,
        CmdSurfaceDefineV2 = 1070,
    };

    // форматы поверхностей (SVGA3dSurfaceFormat)
    enum : uint32_t
    {
        FmtX8R8G8B8 = 1, FmtA8R8G8B8 = 2, FmtR5G6B5 = 3, FmtX1R5G5B5 = 4, FmtA1R5G5B5 = 5, FmtA4R4G4B4 = 6,
        FmtZD32 = 7, FmtZD16 = 8, FmtZD24S8 = 9, FmtZD15S1 = 10, FmtL8 = 11, FmtL4A4 = 12, FmtL16 = 13, FmtL8A8 = 14,
        FmtDxt1 = 15, FmtDxt5 = 19,
    };

    // подсказки буферов вершин и индексов: «точка» = байт
    const uint32_t HintIndexBuffer = 1u << 3, HintVertexBuffer = 1u << 4;

    uint32_t LoadColor(const uint8_t* src, uint32_t fmt)
    {
        if (fmt <= FmtA8R8G8B8)
        {
            uint32_t c;
            std::memcpy(&c, src, 4);
            return fmt == FmtX8R8G8B8 ? c | 0xFF000000u : c;
        }
        uint16_t p;
        std::memcpy(&p, src, 2);
        if (fmt == FmtA4R4G4B4)
            return ((p & 0xF000u) << 12 | (p & 0xF00u) << 8 | (p & 0xF0u) << 4 | (p & 15u)) * 17u;
        const uint32_t green = fmt == FmtR5G6B5 ? ((p >> 5) & 63) * 255 / 63 : ((p >> 5) & 31) * 255 / 31;
        const uint32_t red = ((p >> (fmt == FmtR5G6B5 ? 11 : 10)) & 31) * 255 / 31;
        return (fmt == FmtA1R5G5B5 && !(p & 0x8000) ? 0u : 0xFF000000u) |
            (red << 16) | (green << 8) | ((p & 31) * 255 / 31);
    }

    uint16_t Pack16(uint32_t c, uint32_t fmt)
    {
        if (fmt == FmtR5G6B5)
            return uint16_t(((c >> 8) & 0xF800) | ((c >> 5) & 0x7E0) | ((c >> 3) & 31));
        if (fmt == FmtA4R4G4B4)
            return uint16_t(((c >> 16) & 0xF000) | ((c >> 12) & 0xF00) | ((c >> 8) & 0xF0) | ((c >> 4) & 15));
        return uint16_t((fmt == FmtX1R5G5B5 ? 0x8000 : ((c >> 16) & 0x8000)) |
            ((c >> 9) & 0x7C00) | ((c >> 6) & 0x3E0) | ((c >> 3) & 31));
    }
}


void PcSvga3d::Reset()
{
    if (gl)
    {
        for (auto& kv : surfaces)
        {
            GlForget(kv.second);
        }

        GlResetObjects();
    }

    surfaces.clear();
    contexts.clear();
    draws = clears = dmas = presents = 0;
    firstPresent = lastPresent = {};
    frameMs.fill(0);
    framesOverBudget = frameIntervals = 0;
}


bool PcSvga3d::Compressed(uint32_t format)
{
    return format >= FmtDxt1 && format <= FmtDxt5;
}


uint32_t PcSvga3d::BytesPerPixel(uint32_t format, uint32_t flags)
{
    if (flags & (HintIndexBuffer | HintVertexBuffer))
    {
        return 1;
    }

    switch (format)
    {
    case FmtR5G6B5: case FmtX1R5G5B5: case FmtA1R5G5B5: case FmtA4R4G4B4: case FmtZD16: case FmtZD15S1:
    case FmtL16: case FmtL8A8:
        return 2;

    case FmtL8: case FmtL4A4: case 32:     // ALPHA8
    case 37:                               // BUFFER: вершины и индексы, «точка» = байт
        return 1;

    case 20: case 21: case 27: case 29: case 33:    // BUMPU8V8, BUMPL6V5U5, V8U8, CxV8U8, R_S10E5
        return 2;

    case 23:
        return 3;

    case 24: case 36: case 41:             // ARGB_S10E5, RG_S23E8, A16B16G16R16
        return 8;

    case 25:                               // ARGB_S23E8
        return 16;

    case FmtDxt1:
        return 8;           // байт на блок 4x4

    case 16: case 17: case 18: case FmtDxt5:
        return 16;

    default:
        return 4;
    }
}


PcSvga3d::Mip* PcSvga3d::Image(uint32_t sid, uint32_t face, uint32_t mip)
{
    auto it = surfaces.find(sid);

    if (it == surfaces.end() || face >= 6 || mip >= it->second.mips)
    {
        return nullptr;
    }

    size_t index = (size_t)face * it->second.mips + mip;

    if (index >= it->second.images.size())
    {
        return nullptr;
    }

    Mip* m = &it->second.images[index];
    m->Alloc();
    return m;
}


uint64_t PcSvga3d::SurfaceBytes() const
{
    uint64_t total = 0;

    for (const auto& kv : surfaces)
    {
        for (const Mip& m : kv.second.images)
        {
            total += m.data.capacity();
        }
    }

    return total;
}


std::string PcSvga3d::DefineTop() const
{
    std::vector<DefineKind> top = defineKinds;
    std::sort(top.begin(), top.end(), [](const DefineKind& a, const DefineKind& b) { return a.count > b.count; });

    std::string out;
    char text[96];

    for (size_t i = 0; i < top.size() && i < 3; i++)
    {
        std::snprintf(text, sizeof(text), "%s fmt %u %ux%u flags %X mips %u x%llu", i ? ";" : "", top[i].format, top[i].width,
            top[i].height, top[i].flags, top[i].mips, (unsigned long long)top[i].count);
        out += text;
    }

    return out;
}


// sid, флаги, формат, 6 граней (уровней мип), затем размеры всех уровней всех граней
void PcSvga3d::DefineSurface(const uint32_t* b, uint32_t size)
{
    if (size < 36)
    {
        return;
    }

    defines++;

    Surface s;
    s.flags = b[1];
    s.format = b[2];
    s.mips = std::max<uint32_t>(b[3], 1);
    if (s.mips > 32) return;

    uint32_t faces = 0;

    for (int f = 0; f < 6 && b[3 + f]; f++)
    {
        faces++;
    }

    faces = std::max<uint32_t>(faces, 1);

    uint32_t sizes = (size - 36) / 12;
    if (sizes < faces * s.mips) return;
    uint32_t bpp = BytesPerPixel(s.format, s.flags);
    bool block = Compressed(s.format);

    s.images.resize((size_t)faces * s.mips);

    for (uint32_t i = 0; i < s.images.size() && i < sizes; i++)
    {
        Mip& m = s.images[i];
        m.width = std::max<uint32_t>(b[9 + i * 3], 1);
        m.height = std::max<uint32_t>(b[10 + i * 3], 1);
        m.depth = std::max<uint32_t>(b[11 + i * 3], 1);

        uint32_t w = block ? 1 + (m.width - 1) / 4 : m.width, h = block ? 1 + (m.height - 1) / 4 : m.height;
        const uint64_t limit = 256ull * 1024 * 1024;
        if (w > limit / bpp / h / m.depth) return;
        const uint64_t bytes = (uint64_t)w * bpp * h * m.depth;

        m.pitch = w * bpp;
        m.bytes = (size_t)bytes;

        // буферы вершин и индексов читаются напрямую (images[0].data) — сразу; текстуры и цели — при первом обращении
        if (s.flags & (HintIndexBuffer | HintVertexBuffer))
        {
            m.Alloc();
        }
    }

    // статистика видов поверхностей (поиск циклов создания в госте)
    {
        uint32_t w0 = s.images.empty() ? 0 : s.images[0].width, h0 = s.images.empty() ? 0 : s.images[0].height;
        bool found = false;

        for (DefineKind& k : defineKinds)
        {
            if (k.format == s.format && k.flags == s.flags && k.width == w0 && k.height == h0 && k.mips == s.mips)
            {
                k.count++;
                found = true;
                break;
            }
        }

        if (!found && defineKinds.size() < 64)
        {
            defineKinds.push_back({ s.format, s.flags, w0, h0, s.mips, 1 });
        }
    }

    auto old = surfaces.find(b[0]);

    if (old != surfaces.end())
    {
        GlForget(old->second);
    }

    surfaces[b[0]] = std::move(s);
}


// guest {gmr, offset, pitch}, host {sid, face, mip}, направление (1 — в поверхность, 2 — в память гостя),
// прямоугольники копирования {x,y,z,w,h,d,srcx,srcy,srcz}, в конце — суффикс {12, maximumOffset, flags}
void PcSvga3d::SurfaceDma(const uint32_t* b, uint32_t size)
{
    if (size < 28)
    {
        return;
    }

    dmas++;

    uint32_t gmr = b[0], offset = b[1], gpitch = b[2];
    Mip* m = Image(b[3], b[4], b[5]);
    uint32_t transfer = b[6];

    if (pcTrace && dmas <= 400)
    {
        std::fprintf(pcTrace, "dma %s sid %u gmr %X off %X pitch %u box %u,%u %ux%u src %u,%u surf %s %ux%u\n", transfer == 1 ? "up" : "down",
            b[3], gmr, offset, gpitch, size >= 64 ? b[7] : 0, size >= 64 ? b[8] : 0, size >= 64 ? b[10] : 0, size >= 64 ? b[11] : 0,
            size >= 64 ? b[13] : 0, size >= 64 ? b[14] : 0, m ? "ok" : "MISSING", m ? m->width : 0, m ? m->height : 0);
    }

    auto it = surfaces.find(b[3]);

    if (!m || it == surfaces.end() || (transfer != 1 && transfer != 2))
    {
        return;
    }

    uint32_t bpp = BytesPerPixel(it->second.format, it->second.flags);
    bool block = Compressed(it->second.format);
    uint32_t rest = size - 28;
    uint32_t boxes = (rest % 36 == 12 ? rest - 12 : rest) / 36;

    for (uint32_t i = 0; i < boxes; i++)
    {
        const uint32_t* c = b + 7 + i * 9;
        uint32_t x = c[0], y = c[1], w = c[3], h = c[4], sx = c[6], sy = c[7];

        if (block)
        {
            x /= 4; y /= 4; sx /= 4; sy /= 4; w = (w + 3) / 4; h = (h + 3) / 4;
        }

        uint32_t mw = block ? (m->width + 3) / 4 : m->width, mh = block ? (m->height + 3) / 4 : m->height;

        if (x >= mw || y >= mh)
        {
            continue;
        }

        w = std::min(w, mw - x);
        h = std::min(h, mh - y);
        if (!w || !h) continue;

        const uint64_t rowBytes = (uint64_t)w * bpp;
        const uint64_t lo = (uint64_t)y * m->pitch + (uint64_t)x * bpp;
        const uint64_t hi = lo + (uint64_t)(h - 1) * m->pitch + rowBytes;
        if (hi > m->data.size()) continue;
        const uint64_t column = (uint64_t)offset + (uint64_t)sx * bpp;
        if (column > 0xFFFFFFFFull) continue;
        const uint64_t first = column + (uint64_t)sy * gpitch;
        if (first > 0xFFFFFFFFull) continue;

        // Видеопамять в обеих картах проверяется целиком до memcpy. Упакованную
        // текстуру передаём одним вызовом. Для неполного диапазона оставляем
        // прежнюю обработку отдельных строк, включая выход на границу BAR.
        const bool packed = gmr == 0xFFFFFFFEu && !x && rowBytes == m->pitch &&
            rowBytes == gpitch && hi - lo <= 0xFFFFFFFFull - first;
        const bool replace = packed && transfer == 1 && !lo && hi == m->data.size();
        bool copied = false;
        if (replace)
        {
            copied = dev.Svga3dRead(gmr, (uint32_t)first, m->data.data(), (uint32_t)hi);
            if (copied) m->glNewer = false; // старое изображение полностью замещено
        }
        if (gl && m->glNewer) GlSync(b[3]);
        if (packed && !replace && h > 1)
        {
            uint8_t* dst = m->data.data() + lo;
            copied = transfer == 1 ? dev.Svga3dRead(gmr, (uint32_t)first, dst, (uint32_t)(hi - lo))
                                   : dev.Svga3dWrite(gmr, (uint32_t)first, dst, (uint32_t)(hi - lo));
        }

        for (uint32_t row = 0; !copied && row < h; row++)
        {
            uint64_t g = first + (uint64_t)row * gpitch;
            uint8_t* hostRow = m->data.data() + (size_t)(y + row) * m->pitch + (size_t)x * bpp;

            if (g + (uint64_t)w * bpp > 0xFFFFFFFFull)
            {
                break;
            }

            if (transfer == 1)
            {
                dev.Svga3dRead(gmr, (uint32_t)g, hostRow, w * bpp);
            }
            else
            {
                dev.Svga3dWrite(gmr, (uint32_t)g, hostRow, w * bpp);
            }
        }

        if (gl && transfer == 1)
        {
            GlMarkDirty(b[3], b[4], b[5], lo, hi);
        }
    }
}


// src {sid, face, mip}, dest {sid, face, mip}, прямоугольники {x,y,z,w,h,d,srcx,srcy,srcz}
void PcSvga3d::SurfaceCopy(const uint32_t* b, uint32_t size)
{
    if (size < 24)
    {
        return;
    }

    Mip* src = Image(b[0], b[1], b[2]);
    Mip* dst = Image(b[3], b[4], b[5]);
    auto it = surfaces.find(b[3]);
    auto from = surfaces.find(b[0]);

    if (!src || !dst || it == surfaces.end() || from == surfaces.end())
    {
        return;
    }

    uint32_t bpp = BytesPerPixel(it->second.format, it->second.flags);
    const bool block = Compressed(it->second.format);
    if (bpp != BytesPerPixel(from->second.format, from->second.flags) ||
        Compressed(from->second.format) != block ||
        (block && from->second.format != it->second.format)) return;

    for (uint32_t i = 0; i < (size - 24) / 36; i++)
    {
        const uint32_t* c = b + 6 + i * 9;
        uint32_t x = c[0], y = c[1], w = c[3], h = c[4], sx = c[6], sy = c[7];

        if (x >= dst->width || y >= dst->height || sx >= src->width || sy >= src->height)
        {
            continue;
        }

        w = std::min({ w, dst->width - x, src->width - sx });
        h = std::min({ h, dst->height - y, src->height - sy });
        if (!w || !h) continue;

        if (block)
        {
            // A partial block is valid only on the edge of a mip level.
            if ((sx | sy | x | y) & 3u) continue;
            if ((w & 3u) && x + w != dst->width) continue;
            if ((h & 3u) && y + h != dst->height) continue;
            sx /= 4; sy /= 4; x /= 4; y /= 4;
            w = (w + 3) / 4; h = (h + 3) / 4;
        }
        const uint64_t bytes = uint64_t(w) * bpp;
        const uint64_t in = uint64_t(sy) * src->pitch + uint64_t(sx) * bpp;
        const uint64_t out = uint64_t(y) * dst->pitch + uint64_t(x) * bpp;
        const uint64_t end = out + uint64_t(h - 1) * dst->pitch + bytes;
        if (in + uint64_t(h - 1) * src->pitch + bytes > src->data.size() || end > dst->data.size()) continue;
        if (src == dst && in == out) continue;

        // на видеокарте; не вышло — через память
        if (gl)
        {
            if (src != dst && !block && !((from->second.flags | it->second.flags) & (HintVertexBuffer | HintIndexBuffer)) &&
                GlBlit(b[0], b[1], b[2], b[3], b[4], b[5], (int)sx, (int)sy, (int)w, (int)h, (int)x, (int)y, (int)w, (int)h, false))
            {
                continue;
            }

            if (src->glNewer) GlSync(b[0]);
            if (dst->glNewer) GlSync(b[3]);
            GlMarkDirty(b[3], b[4], b[5], out, end);
        }

        if (bytes == src->pitch && bytes == dst->pitch)
        {
            std::memmove(dst->data.data() + out, src->data.data() + in, (size_t)bytes * h);
            continue;
        }
        const bool backwards = src == dst && y > sy && y < sy + h;
        for (uint32_t row = 0; row < h; row++)
        {
            const size_t r = backwards ? h - row - 1 : row;
            std::memmove(dst->data.data() + out + r * dst->pitch, src->data.data() + in + r * src->pitch, (size_t)bytes);
        }
    }
}


// cid, флаги (1 цвет, 2 глубина, 4 трафарет), цвет ARGB, глубина (float), трафарет, прямоугольники {x,y,w,h}
void PcSvga3d::Clear(const uint32_t* b, uint32_t size)
{
    if (size < 20)
    {
        return;
    }

    clears++;

    Context& ctx = contexts[b[0]];
    uint32_t flags = b[1], color = b[2], stencil = b[4];
    float depth;
    std::memcpy(&depth, &b[3], 4);

    auto fill = [&](const Target& t, uint32_t value, uint32_t mask)
    {
        Mip* m = Image(t.sid, t.face, t.mip);
        auto it = surfaces.find(t.sid);

        if (!m || it == surfaces.end())
        {
            return;
        }

        uint32_t bpp = BytesPerPixel(it->second.format, it->second.flags);
        uint32_t rects = (size - 20) / 16;

        for (uint32_t r = 0; r < std::max<uint32_t>(rects, 1); r++)
        {
            uint32_t x = 0, y = 0, w = m->width, h = m->height;

            if (rects)
            {
                x = b[5 + r * 4]; y = b[6 + r * 4]; w = b[7 + r * 4]; h = b[8 + r * 4];
            }

            if (x >= m->width || y >= m->height)
            {
                continue;
            }

            w = std::min(w, m->width - x);
            h = std::min(h, m->height - y);

            for (uint32_t row = 0; row < h; row++)
            {
                uint8_t* p = m->data.data() + (size_t)(y + row) * m->pitch + (size_t)x * bpp;

                for (uint32_t col = 0; col < w; col++, p += bpp)
                {
                    if (bpp == 4)
                    {
                        uint32_t old;
                        std::memcpy(&old, p, 4);
                        old = (old & ~mask) | (value & mask);
                        std::memcpy(p, &old, 4);
                    }
                    else if (bpp == 2)
                    {
                        uint16_t v = (uint16_t)value;
                        std::memcpy(p, &v, 2);
                    }
                    else
                    {
                        *p = (uint8_t)value;
                    }
                }
            }
        }
    };

    if (flags & 1)
    {
        for (int t = 2; t < 10; t++)
        {
            auto it = surfaces.find(ctx.targets[t].sid);

            if (it == surfaces.end())
            {
                continue;
            }

            uint32_t v = color;

            if (it->second.format >= FmtR5G6B5 && it->second.format <= FmtA4R4G4B4)
            {
                v = Pack16(color, it->second.format);
            }

            fill(ctx.targets[t], v, 0xFFFFFFFFu);
        }
    }

    if (flags & 6)
    {
        const Target& t = ctx.targets[0];
        auto it = surfaces.find(t.sid);

        if (it != surfaces.end())
        {
            uint32_t d = (uint32_t)(std::clamp(depth, 0.0f, 1.0f) * 16777215.0f);

            if (it->second.format == FmtZD24S8)
            {
                uint32_t mask = ((flags & 2) ? 0xFFFFFF00u : 0) | ((flags & 4) ? 0xFFu : 0);
                fill(t, (d << 8) | (stencil & 0xFF), mask);
            }
            else if (it->second.format == FmtZD16)
            {
                fill(t, (uint32_t)(std::clamp(depth, 0.0f, 1.0f) * 65535.0f), 0xFFFF);
            }
            else if (flags & 2)
            {
                uint32_t bits;
                std::memcpy(&bits, &depth, 4);
                fill(t, it->second.format == FmtZD32 ? d : bits, 0xFFFFFFFFu);
            }
        }
    }
}


void PcSvga3d::ToScreen(const Mip& src, int32_t sx, int32_t sy, int32_t dx, int32_t dy, int32_t w, int32_t h, uint32_t format)
{
    std::lock_guard<std::recursive_mutex> screenGuard(dev.Svga3dScreenLock());

    PcSvga3dHost::Screen screen;

    if (!dev.Svga3dScreen(screen) || !screen.base)
    {
        return;
    }

    // Обрезаем прямоугольник один раз, по границам источника и экрана.
    const int64_t left = std::max({int64_t{0}, -int64_t{sx}, -int64_t{dx}});
    const int64_t top = std::max({int64_t{0}, -int64_t{sy}, -int64_t{dy}});
    const int64_t right = std::min({int64_t{w}, int64_t{src.width} - sx, int64_t{screen.width} - dx});
    const int64_t bottom = std::min({int64_t{h}, int64_t{src.height} - sy, int64_t{screen.height} - dy});
    if (left >= right || top >= bottom)
    {
        return;
    }

    if (format < FmtX8R8G8B8 || format > FmtA4R4G4B4) return;
    const size_t srcPixel = format >= FmtR5G6B5 ? 2 : 4;
    const size_t count = (size_t)(right - left);
    const size_t srcX = (size_t)(sx + left) * srcPixel;
    const size_t dstX = (size_t)(dx + left) * 4;
    if (srcX + count * srcPixel > src.pitch || dstX + count * 4 > screen.pitch ||
        (size_t)(sy + bottom - 1) * src.pitch + srcX + count * srcPixel > src.data.size())
    {
        return;
    }

    for (int64_t row = top; row < bottom; row++)
    {
        const uint8_t* in = src.data.data() + (size_t)(sy + row) * src.pitch + srcX;
        uint8_t* out = screen.base + (size_t)(dy + row) * screen.pitch + dstX;
        if (srcPixel == 2)
        {
            for (size_t col = 0; col < count; col++)
            {
                const uint32_t px = 0xFF000000u | LoadColor(in + col * 2, format);
                std::memcpy(out + col * 4, &px, 4);
            }
        }
        else
        {
            for (size_t col = 0; col < count; col++)
            {
                uint32_t px;
                std::memcpy(&px, in + col * 4, 4);
                px |= 0xFF000000u;
                std::memcpy(out + col * 4, &px, 4);
            }
        }
    }
}


namespace
{
    struct ScopeNs
    {
        uint64_t& total;
        std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
        explicit ScopeNs(uint64_t& t) : total(t) {}
        ~ScopeNs() { total += (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count(); }
    };
}


void PcSvga3d::RecordPresent()
{
    ++presents;
#if defined(DIMOBOX_ANDROID)
    AndroidPresentMeter::Record();
#endif
    if (!measureFrames)
    {
        return;
    }

    using namespace std::chrono;
    const auto now = steady_clock::now();
    if (lastPresent == steady_clock::time_point{})
    {
        firstPresent = now;
    }
    else if (lastPresent - firstPresent >= seconds(5))
    {
        const auto elapsed = now - lastPresent;
        const auto ms = duration_cast<milliseconds>(elapsed).count();
        ++frameMs[(size_t)std::min<int64_t>(ms, frameMs.size() - 1)];
        ++frameIntervals;
        if (elapsed > nanoseconds(16666667))
        {
            ++framesOverBudget;
        }
    }
    lastPresent = now;
}


void PcSvga3d::Command(uint32_t id, const uint32_t* b, uint32_t size)
{
    ScopeNs scope(nsCommand);

    switch (id)
    {
    case CmdSurfaceDefine:
        DefineSurface(b, size);
        break;

    case CmdSurfaceDefineV2:
        // как SURFACE_DEFINE, но после формата ещё multisampleCount и autogenFilter
        if (size >= 44)
        {
            std::vector<uint32_t> v(b, b + size / 4);
            v.erase(v.begin() + 9, v.begin() + 11);
            DefineSurface(v.data(), size - 8);
        }
        break;

    case CmdSurfaceDestroy:
        if (size >= 4)
        {
            auto it = surfaces.find(b[0]);

            if (it != surfaces.end())
            {
                GlForget(it->second);
                surfaces.erase(it);
                destroys++;
            }
        }
        break;

    case 1043:  // SURFACE_STRETCHBLT: src, dst {sid, face, mip}, boxSrc, boxDest {x,y,z,w,h,d}, режим (0 точки, 1 линейно)
    {
        if (size < 76) break;
        Mip* src = Image(b[0], b[1], b[2]);
        Mip* dst = Image(b[3], b[4], b[5]);
        const uint32_t sx=b[6], sy=b[7], sw=b[9], sh=b[10], dx=b[12], dy=b[13], dw=b[15], dh=b[16];
        if (!src || !dst || !sw || !sh || !dw || !dh || b[8] || b[14] ||
            sx >= src->width || sy >= src->height || sw > src->width - sx || sh > src->height - sy ||
            dx >= dst->width || dy >= dst->height || dw > dst->width - dx || dh > dst->height - dy) break;
        const auto& sf = surfaces.at(b[0]);
        const auto& df = surfaces.at(b[3]);
        if ((sf.flags | df.flags) & (HintIndexBuffer | HintVertexBuffer)) break;
        if (src != dst && GlOn() && GlBlit(b[0], b[1], b[2], b[3], b[4], b[5],
            sx, sy, sw, sh, dx, dy, dw, dh, b[18] == 1)) break;
        if (sf.format < 1 || sf.format > 6 || df.format < 1 || df.format > 6) break;
        const size_t sb = BytesPerPixel(sf.format, sf.flags), db = BytesPerPixel(df.format, df.flags);
        if (src->glNewer) GlSync(b[0]);
        if (dst->glNewer) GlSync(b[3]);
        const uint8_t* input = src->data.data() + size_t(sy) * src->pitch + size_t(sx) * sb;
        size_t pitch = src->pitch;
        std::vector<uint8_t> saved;
        if (src == dst)
        {
            // Read the original rectangle even when the write covers later samples.
            saved.resize(sw * sb * sh);
            for (size_t y = 0; y < sh; ++y)
                std::memcpy(saved.data() + y * sw * sb, input + y * pitch, sw * sb);
            pitch = sw * sb;
            input = saved.data();
        }
        struct SampleAxis { uint32_t first, second, weight; };
        auto axis = [](uint32_t p, uint32_t n, uint32_t count, bool linear) -> SampleAxis
        {
            // Map pixel centres, clamp the taps to the source rectangle.
            uint64_t center = (uint64_t(2) * p + 1) * n;
            if (!linear)
            {
                uint32_t i = uint32_t(center / (2ull * count));
                return {i, i, 0};
            }
            if (center <= count) return {0, 0, 0};
            const uint64_t pos = ((center - count) / (2ull * count)) * 256 +
                ((center - count) % (2ull * count)) * 128 / count;
            const uint32_t i = uint32_t(pos >> 8);
            return {i, std::min(i + 1, n - 1), uint32_t(pos & 255)};
        };
        auto mix = [](uint32_t a, uint32_t c, uint32_t weight)
        {
            const uint32_t mask = 0x00FF00FF;
            auto pair = [&](uint32_t l, uint32_t r) {
                return ((((l & mask) * (256 - weight) + (r & mask) * weight) + 0x00800080) >> 8) & mask;
            };
            return pair(a, c) | (pair(a >> 8, c >> 8) << 8);
        };
        const bool linear = b[18] == 1;
        // Keep the lookup table bounded even for very wide one-row surfaces.
        std::vector<SampleAxis> columns(std::min(dw, 16384u));
        for (uint32_t x = 0; x < columns.size(); ++x) columns[x] = axis(x, sw, dw, linear);
        for (uint32_t y = 0; y < dh; ++y)
        {
            const auto v = axis(y, sh, dh, linear);
            auto* out = dst->data.data() + size_t(dy + y) * dst->pitch + size_t(dx) * db;
            for (uint32_t x = 0; x < dw; ++x, out += db)
            {
                const auto u = x < columns.size() ? columns[x] : axis(x, sw, dw, linear);
                auto sample = [&](uint32_t row) {
                    const auto* line = input + row * pitch;
                    const uint32_t c = LoadColor(line + u.first * sb, sf.format);
                    return u.weight ? mix(c, LoadColor(line + u.second * sb, sf.format), u.weight) : c;
                };
                const uint32_t color = v.weight ? mix(sample(v.first), sample(v.second), v.weight) : sample(v.first);
                if (db == 4) std::memcpy(out, &color, 4);
                else { const uint16_t p = Pack16(color, df.format); std::memcpy(out, &p, 2); }
            }
        }
        if (gl) GlMarkDirty(b[3], b[4], b[5], 0, dst->data.size());
        break;
    }

    case CmdSurfaceCopy:
        SurfaceCopy(b, size);
        break;

    case CmdSurfaceDma:
    {
        ScopeNs t(nsDma);
        GlOn();
        SurfaceDma(b, size);
        break;
    }

    case CmdContextDefine:
        if (size >= 4)
        {
            Context& c = contexts[b[0]];
            c = Context{};
            // Повторно созданный контекст с тем же cid не наследует кэш uniform.
            c.constGen = (++contextsMade) << 32;

            // разумные значения, пока драйвер их не задал
            c.rs[47] = 0xF;         // COLORWRITEENABLE
            c.rs[36] = 4;           // ZFUNC = LESSEQUAL
            c.rs[35] = 1;           // CULLMODE = NONE
            c.rs[32] = 2;           // SRCBLEND = ONE
            c.rs[33] = 1;           // DSTBLEND = ZERO
            c.rs[34] = 1;           // BLENDEQUATION = ADD
        }
        break;

    case 1047:  // SETTRANSFORM: cid, тип, матрица
        if (size >= 72 && b[1] < 16)
        {
            std::memcpy(contexts[b[0]].transform[b[1]], b + 2, 64);
        }
        break;

    case 1066:  // END_QUERY: cid, тип, {gmr, смещение}
    case 1067:  // WAIT_FOR_QUERY: результат сразу готов (всё рисуется синхронно)
        if (size >= 16)
        {
            const uint32_t result[3] = { 12, 1, 1 };    // размер, SUCCEEDED, «образцы прошли»

            dev.Svga3dWrite(b[2], b[3], result, sizeof(result));
        }
        break;

    case 1048:  // SETZRANGE: cid, min, max
        if (size >= 12)
        {
            Context& c = contexts[b[0]];
            std::memcpy(&c.zmin, &b[1], 4);
            std::memcpy(&c.zmax, &b[2], 4);
        }
        break;

    case 1049:  // SETRENDERSTATE: cid, пары {состояние, значение}
        if (size >= 4)
        {
            Context& c = contexts[b[0]];

            for (uint32_t i = 0; i < (size - 4) / 8; i++)
            {
                if (b[1 + i * 2] < 256)
                {
                    c.rs[b[1 + i * 2]] = b[2 + i * 2];
                }
            }
        }
        break;

    case 1051:  // SETTEXTURESTATE: cid, тройки {стадия, имя, значение}
        if (size >= 4)
        {
            Context& c = contexts[b[0]];

            for (uint32_t i = 0; i < (size - 4) / 12; i++)
            {
                uint32_t stage = b[1 + i * 3], name = b[2 + i * 3];

                if (stage < 16 && name < 32)
                {
                    c.ts[stage][name] = b[3 + i * 3];
                }
            }
        }
        break;

    case 1055:  // SETVIEWPORT: cid, x, y, w, h
        if (size >= 20)
        {
            Context& c = contexts[b[0]];

            for (int i = 0; i < 4; i++)
            {
                c.viewport[i] = (float)b[1 + i];
            }
        }
        break;

    case 1064:  // SETSCISSORRECT: cid, x, y, w, h
        if (size >= 20)
        {
            Context& c = contexts[b[0]];

            for (int i = 0; i < 4; i++)
            {
                c.scissor[i] = b[1 + i];
            }
        }
        break;

    case 1059:  // SHADER_DEFINE: cid, shid, тип (1 вершинный, 2 пиксельный), байткод
        if (size >= 16 && (b[2] == 1 || b[2] == 2))
        {
            auto shader = std::make_shared<Sm3::Shader>();

            if (shader->Parse(b + 3, (size - 12) / 4))
            {
                contexts[b[0]].shaders[(b[2] << 24) | b[1]] = shader;
            }
        }
        break;

    case 1060:  // SHADER_DESTROY: cid, shid, тип
        if (size >= 12)
        {
            contexts[b[0]].shaders.erase((b[2] << 24) | b[1]);
        }
        break;

    case 1061:  // SET_SHADER: cid, тип, shid
        if (size >= 12)
        {
            Context& c = contexts[b[0]];
            (b[1] == 1 ? c.vs : c.ps) = b[2];
        }
        break;

    case 1062:  // SET_SHADER_CONST: cid, регистр, тип шейдера, тип константы (0 float, 1 int, 2 bool), значения по 4
        if (size >= 32)
        {
            Context& c = contexts[b[0]];
            uint32_t reg = b[1], count = (size - 16) / 16;
            bool vs = b[2] == 1;
            // D3D9 повторно задаёт одинаковые константы при смене материала.
            // Загрузка uniform нужна только после фактического изменения.
            if (b[3] < 2)
            {
                static_assert(sizeof(Sm3::Vec4) == 16 && sizeof(c.vsInt[0]) == 16);
                uint32_t limit = b[3] == 0 ? 256 : 16;
                if (reg >= limit) break;
                size_t bytes = std::min(count, limit - reg) * 16;
                void* dst = b[3] == 0 ? (void*)&(vs ? c.vsConst : c.psConst)[reg]
                                      : (void*)&(vs ? c.vsInt : c.psInt)[reg];
                if (std::memcmp(dst, b + 4, bytes))
                {
                    std::memcpy(dst, b + 4, bytes);
                    ++c.constGen;
                }
            }
            else if (b[3] == 2 && reg < 16)
            {
                bool* dst = (vs ? c.vsBool : c.psBool) + reg;
                for (uint32_t i = 0; i < std::min(count, 16u - reg); ++i)
                {
                    bool value = b[4 + i * 4] != 0;
                    if (dst[i] != value) { dst[i] = value; ++c.constGen; }
                }
            }
        }
        break;

    case CmdContextDestroy:
        if (size >= 4) contexts.erase(b[0]);
        break;

    case CmdSetRenderTarget:
        // cid, тип (0 глубина, 1 трафарет, 2.. цвет), {sid, face, mip}
        if (size >= 20 && b[1] < 10)
        {
            contexts[b[0]].targets[b[1]] = Target{ b[2], b[3], b[4] };
        }
        break;

    case CmdClear:
        if (GlOn()) GlClear(b, size);
        else Clear(b, size);
        break;

    case CmdDrawPrimitives:
    {
        ScopeNs t(nsDraw);

        if (GlOn()) GlDraw(b, size);
        else Draw(b, size);
        break;
    }

    case CmdPresent:
    case CmdPresentReadback:
    {
        // sid, затем {x, y, w, h, srcx, srcy}
        if (size < 4)
        {
            break;
        }

        RecordPresent();

        if (gl) GlSync(b[0]);

        Mip* m = Image(b[0], 0, 0);
        auto it = surfaces.find(b[0]);

        for (uint32_t i = 0; m && it != surfaces.end() && i < (size - 4) / 24; i++)
        {
            const uint32_t* r = b + 1 + i * 6;
            ToScreen(*m, (int32_t)r[4], (int32_t)r[5], (int32_t)r[0], (int32_t)r[1], (int32_t)r[2], (int32_t)r[3], it->second.format);
        }
        break;
    }

    case CmdBlitSurfaceToScreen:
    {
        // {sid, face, mip}, srcRect {l,t,r,b}, экран, destRect {l,t,r,b}, отсечение — без масштабирования
        if (size < 48 || b[7] != 0)
        {
            break;
        }

        RecordPresent();

        if (gl) GlSync(b[0]);

        Mip* m = Image(b[0], b[1], b[2]);
        auto it = surfaces.find(b[0]);

        if (m && it != surfaces.end())
        {
            int32_t w = std::min((int32_t)b[5] - (int32_t)b[3], (int32_t)b[10] - (int32_t)b[8]);
            int32_t h = std::min((int32_t)b[6] - (int32_t)b[4], (int32_t)b[11] - (int32_t)b[9]);
            ToScreen(*m, (int32_t)b[3], (int32_t)b[4], (int32_t)b[8], (int32_t)b[9], w, h, it->second.format);
        }
        break;
    }

    case 1999:
        // своя команда Dimobox: строка журнала d3d9-прокси гостя -> trace.txt (машина без окна)
        if (pcTrace && size)
        {
            std::fprintf(pcTrace, "d3d9: %.*s\n", (int)strnlen((const char*)b, size), (const char*)b);
            std::fflush(pcTrace);
        }
        break;

    default:
        break;
    }
}
