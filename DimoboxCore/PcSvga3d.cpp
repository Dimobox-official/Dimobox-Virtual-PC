#include "PcSvga3d.h"
#include "PcMachine.h"
#include "PcVmsvga.h"
#include "PcFrontend.h"
#include <algorithm>
#include <chrono>
#include <cstring>
#include <cstdio>
#include "PcBios.h"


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

    return index < it->second.images.size() ? &it->second.images[index] : nullptr;
}


// sid, флаги, формат, 6 граней (уровней мип), затем размеры всех уровней всех граней
void PcSvga3d::DefineSurface(const uint32_t* b, uint32_t size)
{
    if (size < 36)
    {
        return;
    }

    Surface s;
    s.flags = b[1];
    s.format = b[2];
    s.mips = std::max<uint32_t>(b[3], 1);

    uint32_t faces = 0;

    for (int f = 0; f < 6 && b[3 + f]; f++)
    {
        faces++;
    }

    faces = std::max<uint32_t>(faces, 1);

    uint32_t sizes = (size - 36) / 12;
    uint32_t bpp = BytesPerPixel(s.format, s.flags);
    bool block = Compressed(s.format);

    s.images.resize((size_t)faces * s.mips);

    for (uint32_t i = 0; i < s.images.size() && i < sizes; i++)
    {
        Mip& m = s.images[i];
        m.width = std::max<uint32_t>(b[9 + i * 3], 1);
        m.height = std::max<uint32_t>(b[10 + i * 3], 1);
        m.depth = std::max<uint32_t>(b[11 + i * 3], 1);

        uint32_t w = block ? (m.width + 3) / 4 : m.width, h = block ? (m.height + 3) / 4 : m.height;
        uint64_t bytes = (uint64_t)w * bpp * h * m.depth;

        // защита от огромных запросов гостя
        if (bytes > 256ull * 1024 * 1024)
        {
            return;
        }

        m.pitch = w * bpp;
        m.data.assign((size_t)bytes, 0);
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

    if (!m || it == surfaces.end())
    {
        return;
    }

    // текстура на видеокарте новее памяти: сначала прочитать (и для записи части поверхности)
    if (gl)
    {
        GlSync(b[3]);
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

        for (uint32_t row = 0; row < h; row++)
        {
            uint64_t g = (uint64_t)offset + (uint64_t)(sy + row) * gpitch + (uint64_t)sx * bpp;
            uint8_t* hostRow = m->data.data() + (size_t)(y + row) * m->pitch + (size_t)x * bpp;

            if (g + (uint64_t)w * bpp > 0xFFFFFFFFull)
            {
                break;
            }

            if (transfer == 1)
            {
                dev.GmrRead(gmr, (uint32_t)g, hostRow, w * bpp);
            }
            else
            {
                dev.GmrWrite(gmr, (uint32_t)g, hostRow, w * bpp);
            }
        }

        if (gl && transfer == 1)
        {
            uint64_t lo = (uint64_t)y * m->pitch + (uint64_t)x * bpp;
            GlMarkDirty(b[3], b[4], b[5], lo, lo + (uint64_t)(h ? h - 1 : 0) * m->pitch + (uint64_t)w * bpp);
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

    if (!src || !dst || it == surfaces.end() || Compressed(it->second.format))
    {
        return;
    }

    uint32_t bpp = BytesPerPixel(it->second.format, it->second.flags);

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

        // на видеокарте; не вышло — через память
        if (gl)
        {
            if (GlBlit(b[0], b[1], b[2], b[3], b[4], b[5], (int)sx, (int)sy, (int)w, (int)h, (int)x, (int)y, (int)w, (int)h, false))
            {
                continue;
            }

            GlSync(b[0]);
            GlSync(b[3]);
            GlMarkDirty(b[3], b[4], b[5], 0, ~0ull);
        }

        for (uint32_t row = 0; row < h; row++)
        {
            std::memmove(dst->data.data() + (size_t)(y + row) * dst->pitch + (size_t)x * bpp,
                src->data.data() + (size_t)(sy + row) * src->pitch + (size_t)sx * bpp, (size_t)w * bpp);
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

            if (it->second.format == FmtR5G6B5)
            {
                v = ((color >> 8) & 0xF800) | ((color >> 5) & 0x07E0) | ((color >> 3) & 0x1F);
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
    std::lock_guard<std::recursive_mutex> screenGuard(dev.screenLock);

    // без Screen Object (драйвер VMware для Windows: кадровый буфер + UPDATE) — прямо в видеопамять
    const bool toVram = !dev.screenOn;
    const uint32_t screenW = toVram ? dev.s.width : dev.screenW, screenH = toVram ? dev.s.height : dev.screenH;
    const uint32_t vramPitch = dev.Pitch();

    if (toVram && (dev.s.bpp != 32 || (size_t)vramPitch * screenH > dev.m.vram.size()))
    {
        return;
    }

    for (int32_t row = 0; row < h; row++)
    {
        int32_t ys = sy + row, yd = dy + row;

        if (ys < 0 || yd < 0 || (uint32_t)ys >= src.height || (uint32_t)yd >= screenH)
        {
            continue;
        }

        for (int32_t col = 0; col < w; col++)
        {
            int32_t xs = sx + col, xd = dx + col;

            if (xs < 0 || xd < 0 || (uint32_t)xs >= src.width || (uint32_t)xd >= screenW)
            {
                continue;
            }

            uint32_t px;

            if (format == FmtR5G6B5)
            {
                uint16_t v;
                std::memcpy(&v, src.data.data() + (size_t)ys * src.pitch + (size_t)xs * 2, 2);
                px = ((v & 0xF800u) << 8) | ((v & 0x07E0u) << 5) | ((v & 0x1Fu) << 3);
            }
            else
            {
                std::memcpy(&px, src.data.data() + (size_t)ys * src.pitch + (size_t)xs * 4, 4);
            }

            px |= 0xFF000000u;

            if (toVram)
            {
                std::memcpy(dev.m.vram.data() + (size_t)yd * vramPitch + (size_t)xd * 4, &px, 4);
            }
            else
            {
                dev.screen[(size_t)yd * dev.screenW + xd] = px;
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
            }
        }
        break;

    case 1043:  // SURFACE_STRETCHBLT: src, dst {sid, face, mip}, boxSrc, boxDest {x,y,z,w,h,d}, режим (0 точки, 1 линейно)
        if (size >= 76 && GlOn())
        {
            GlBlit(b[0], b[1], b[2], b[3], b[4], b[5], (int)b[6], (int)b[7], (int)b[9], (int)b[10], (int)b[12], (int)b[13], (int)b[15], (int)b[16], b[18] == 1);
        }
        break;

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

            dev.GmrWrite(b[2], b[3], result, sizeof(result));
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
            c.constGen++;
            uint32_t reg = b[1], count = (size - 16) / 16;
            bool vs = b[2] == 1;

            for (uint32_t i = 0; i < count; i++)
            {
                const uint32_t* v = b + 4 + i * 4;
                uint32_t r = reg + i;

                if (b[3] == 0 && r < 256)
                {
                    std::memcpy(&(vs ? c.vsConst : c.psConst)[r], v, 16);
                }
                else if (b[3] == 1 && r < 16)
                {
                    std::memcpy((vs ? c.vsInt : c.psInt)[r], v, 16);
                }
                else if (b[3] == 2 && r < 16)
                {
                    (vs ? c.vsBool : c.psBool)[r] = v[0] != 0;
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

        presents++;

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

        presents++;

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

    default:
        break;
    }
}
