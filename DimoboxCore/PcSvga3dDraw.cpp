#include "PcSvga3d.h"
#include "PcSm3Filter.h"
#include "PcVmsvga.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <cstdio>
#include "PcBios.h"


// Программная отрисовка SVGA3D (VGPU9): выборка вершин, вершинный шейдер, отсечение по w и z, треугольники с
// перспективной интерполяцией, пиксельный шейдер, глубина, смешение. Номера состояний — svga3d_reg.h
namespace
{
    enum : uint32_t
    {
        RsZEnable = 1, RsZWriteEnable = 2, RsBlendEnable = 5, RsSrcBlend = 32, RsDstBlend = 33, RsBlendEquation = 34,
        RsCullMode = 35, RsZFunc = 36, RsFrontWinding = 43, RsColorWriteEnable = 47,
    };

    enum : uint32_t
    {
        TsBindTexture = 1, TsAddressU = 8, TsAddressV = 9, TsMagFilter = 11, TsMinFilter = 12,
    };

    using Sm3::Vec4;

    float Half(uint16_t h)
    {
        uint32_t s = (h >> 15) & 1, e = (h >> 10) & 0x1F, m = h & 0x3FF;
        float v = e == 0 ? std::ldexp((float)m, -24) : e == 31 ? INFINITY : std::ldexp((float)(m | 0x400), (int)e - 25);
        return s ? -v : v;
    }

    // атрибут вершины SVGA3dDeclType -> float4 (по умолчанию 0,0,0,1)
    Vec4 Fetch(uint32_t type, const uint8_t* p, size_t avail)
    {
        Vec4 v{ 0, 0, 0, 1 };
        static const uint8_t sizes[] = { 4, 8, 12, 16, 4, 4, 4, 8, 4, 4, 8, 4, 8, 4, 4, 4, 8 };

        if (type > 16 || avail < sizes[type])
        {
            return v;
        }

        auto f = [&](int i) { float x; std::memcpy(&x, p + i * 4, 4); return x; };
        auto s16 = [&](int i) { int16_t x; std::memcpy(&x, p + i * 2, 2); return x; };
        auto u16 = [&](int i) { uint16_t x; std::memcpy(&x, p + i * 2, 2); return x; };

        switch (type)
        {
        case 0: v.x = f(0); break;
        case 1: v.x = f(0); v.y = f(1); break;
        case 2: v.x = f(0); v.y = f(1); v.z = f(2); break;
        case 3: v.x = f(0); v.y = f(1); v.z = f(2); v.w = f(3); break;
        case 4: v.x = p[2] / 255.0f; v.y = p[1] / 255.0f; v.z = p[0] / 255.0f; v.w = p[3] / 255.0f; break;
        case 5: v.x = p[0]; v.y = p[1]; v.z = p[2]; v.w = p[3]; break;
        case 6: v.x = s16(0); v.y = s16(1); break;
        case 7: v.x = s16(0); v.y = s16(1); v.z = s16(2); v.w = s16(3); break;
        case 8: v.x = p[0] / 255.0f; v.y = p[1] / 255.0f; v.z = p[2] / 255.0f; v.w = p[3] / 255.0f; break;
        case 9: v.x = std::max(s16(0) / 32767.0f, -1.0f); v.y = std::max(s16(1) / 32767.0f, -1.0f); break;
        case 10: for (int i = 0; i < 4; i++) v[i] = std::max(s16(i) / 32767.0f, -1.0f); break;
        case 11: v.x = u16(0) / 65535.0f; v.y = u16(1) / 65535.0f; break;
        case 12: for (int i = 0; i < 4; i++) v[i] = u16(i) / 65535.0f; break;
        case 15: v.x = Half(u16(0)); v.y = Half(u16(1)); break;
        case 16: for (int i = 0; i < 4; i++) v[i] = Half(u16(i)); break;
        default:
        {
            uint32_t d;
            std::memcpy(&d, p, 4);
            v.x = (float)(d & 0x3FF); v.y = (float)((d >> 10) & 0x3FF); v.z = (float)((d >> 20) & 0x3FF);

            if (type == 14)
            {
                for (int i = 0; i < 3; i++)
                {
                    float x = v[i] >= 512 ? v[i] - 1024 : v[i];
                    v[i] = std::max(x / 511.0f, -1.0f);
                }
            }
            break;
        }
        }

        return v;
    }

    struct Vtx
    {
        Vec4 pos;
        Vec4 var[12];       // по ключам varyingKeys
    };

    float Blend(uint32_t factor, float src, float dst, float srcA, float dstA)
    {
        switch (factor)
        {
        case 1: return 0;
        case 2: return 1;
        case 3: return src;
        case 4: return 1 - src;
        case 5: return srcA;
        case 6: return 1 - srcA;
        case 7: return dstA;
        case 8: return 1 - dstA;
        case 9: return dst;
        case 10: return 1 - dst;
        case 11: return std::min(srcA, 1 - dstA);
        default: return 1;
        }
    }

    bool DepthPass(uint32_t func, float z, float stored)
    {
        switch (func)
        {
        case 1: return false;
        case 2: return z < stored;
        case 3: return z == stored;
        case 4: return z <= stored;
        case 5: return z > stored;
        case 6: return z != stored;
        case 7: return z >= stored;
        default: return true;
        }
    }

    Vec4 Sample(void* user, int sampler, const Vec4& coord, float lod, int mode)
    {
        return static_cast<PcSvga3d*>(user)->Sample(sampler, coord, lod, mode);
    }
}


Vec4 PcSvga3d::Sample(int sampler, const Vec4& coord, float lod, int mode)
{
    (void)lod;
    (void)mode;

    if (!drawCtx || sampler < 0 || sampler >= 16)
    {
        return Vec4{ 0, 0, 0, 1 };
    }

    const uint32_t* ts = drawCtx->ts[sampler];
    auto it = surfaces.find(ts[TsBindTexture]);
    if (it == surfaces.end() || !it->second.mips || it->second.images.empty())
    {
        return Vec4{ 0, 0, 0, 1 };
    }

    // Sample always addresses face 0, mip 0. Keep Image's lazy allocation
    // without looking up the same surface a second time for every fragment.
    Mip* m = &it->second.images.front();
    m->Alloc();
    if (m->data.empty() || !m->width || !m->height) return Vec4{ 0, 0, 0, 1 };
    const uint32_t format = it->second.format;
    const bool rgba = (format == 1 || format == 2) && !(it->second.flags & ((1u << 3) | (1u << 4)));
    const bool compressed = !rgba && Compressed(format);
    const uint32_t bpp = rgba ? 4 : compressed ? 0 : BytesPerPixel(format, it->second.flags);

    auto address = [](int i, uint32_t mode, uint32_t size) -> int
    {
        if ((uint32_t)i < size) return i;

        switch (mode)
        {
        case 2:     // MIRROR
        {
            int period = (int)size * 2;
            int k = i % period;
            if (k < 0) k += period;
            return k < (int)size ? k : period - 1 - k;
        }
        case 3: case 4: case 6:     // CLAMP, BORDER, EDGE
            return std::clamp(i, 0, (int)size - 1);
        default:    // WRAP
            if (!(size & (size - 1))) return (int)((uint32_t)i & (size - 1));
            int k = i % (int)size;
            return k < 0 ? k + (int)size : k;
        }
    };

    auto rgbaTexel = [&](int x, int y) -> Vec4
    {
        const uint8_t* p = m->data.data() + (size_t)y * m->pitch + (size_t)x * 4;
        return Vec4{ p[2] / 255.0f, p[1] / 255.0f, p[0] / 255.0f, format == 1 ? 1.0f : p[3] / 255.0f };
    };
    auto texel = [&](int x, int y) -> Vec4
    {
        if (compressed)
        {
            // DXT1/3/5: цвета блока 4x4
            uint32_t bw = (m->width + 3) / 4;
            const uint8_t* blk = m->data.data() + ((size_t)(y / 4) * bw + (size_t)(x / 4)) * (format == 15 ? 8 : 16);

            if ((size_t)(blk - m->data.data()) + (format == 15 ? 8 : 16) > m->data.size())
            {
                return Vec4{ 0, 0, 0, 1 };
            }

            const uint8_t* cb = format == 15 ? blk : blk + 8;
            uint16_t c0 = (uint16_t)(cb[0] | (cb[1] << 8)), c1 = (uint16_t)(cb[2] | (cb[3] << 8));
            uint32_t bits = (uint32_t)cb[4] | ((uint32_t)cb[5] << 8) | ((uint32_t)cb[6] << 16) | ((uint32_t)cb[7] << 24);
            int idx = (bits >> (2 * ((y & 3) * 4 + (x & 3)))) & 3;
            auto unpack = [](uint16_t c, float* o) { o[0] = ((c >> 11) & 31) / 31.0f; o[1] = ((c >> 5) & 63) / 63.0f; o[2] = (c & 31) / 31.0f; };
            float a[3], b[3], col[3];
            unpack(c0, a);
            unpack(c1, b);
            float alpha = 1;

            for (int k = 0; k < 3; k++)
            {
                if (c0 > c1 || format != 15)
                {
                    col[k] = idx == 0 ? a[k] : idx == 1 ? b[k] : idx == 2 ? (2 * a[k] + b[k]) / 3 : (a[k] + 2 * b[k]) / 3;
                }
                else
                {
                    col[k] = idx == 0 ? a[k] : idx == 1 ? b[k] : idx == 2 ? (a[k] + b[k]) / 2 : 0;
                }
            }

            if (format == 15 && c0 <= c1 && idx == 3)
            {
                alpha = 0;
            }
            else if (format == 16 || format == 17)
            {
                int n = (y & 3) * 4 + (x & 3);
                alpha = ((blk[n / 2] >> ((n & 1) * 4)) & 0xF) / 15.0f;
            }
            else if (format == 18 || format == 19)
            {
                float a0 = blk[0], a1 = blk[1];
                uint64_t ab = 0;
                for (int k = 0; k < 6; k++) ab |= (uint64_t)blk[2 + k] << (8 * k);
                int ai = (int)((ab >> (3 * ((y & 3) * 4 + (x & 3)))) & 7);
                float av = ai == 0 ? a0 : ai == 1 ? a1 : a0 > a1 ? ((8 - ai) * a0 + (ai - 1) * a1) / 7 :
                    ai == 6 ? 0.0f : ai == 7 ? 255.0f : ((6 - ai) * a0 + (ai - 1) * a1) / 5;
                alpha = av / 255.0f;
            }

            return Vec4{ col[0], col[1], col[2], alpha };
        }

        const uint8_t* p = m->data.data() + (size_t)y * m->pitch + (size_t)x * bpp;

        switch (format)
        {
        case 1: return Vec4{ p[2] / 255.0f, p[1] / 255.0f, p[0] / 255.0f, 1 };
        case 3: { uint16_t c = (uint16_t)(p[0] | (p[1] << 8)); return Vec4{ ((c >> 11) & 31) / 31.0f, ((c >> 5) & 63) / 63.0f, (c & 31) / 31.0f, 1 }; }
        case 4: case 5: { uint16_t c = (uint16_t)(p[0] | (p[1] << 8)); return Vec4{ ((c >> 10) & 31) / 31.0f, ((c >> 5) & 31) / 31.0f, (c & 31) / 31.0f, format == 4 || (c >> 15) ? 1.0f : 0.0f }; }
        case 6: { uint16_t c = (uint16_t)(p[0] | (p[1] << 8)); return Vec4{ ((c >> 8) & 15) / 15.0f, ((c >> 4) & 15) / 15.0f, (c & 15) / 15.0f, ((c >> 12) & 15) / 15.0f }; }
        case 11: return Vec4{ p[0] / 255.0f, p[0] / 255.0f, p[0] / 255.0f, 1 };
        case 13: { float l = (p[0] | (p[1] << 8)) / 65535.0f; return Vec4{ l, l, l, 1 }; }
        case 14: return Vec4{ p[0] / 255.0f, p[0] / 255.0f, p[0] / 255.0f, p[1] / 255.0f };
        case 32: return Vec4{ 0, 0, 0, p[0] / 255.0f };
        default: return Vec4{ p[2] / 255.0f, p[1] / 255.0f, p[0] / 255.0f, p[3] / 255.0f };
        }
    };

    float u = coord.x * m->width - 0.5f, v = coord.y * m->height - 0.5f;
    bool linear = ts[TsMagFilter] >= 2 || ts[TsMinFilter] >= 2;

    if (!linear)
    {
        int x = address((int)std::floor(coord.x * m->width), ts[TsAddressU], m->width);
        int y = address((int)std::floor(coord.y * m->height), ts[TsAddressV], m->height);
        return rgba ? rgbaTexel(x, y) : texel(x, y);
    }

    int x0 = (int)std::floor(u), y0 = (int)std::floor(v);
    float fx = u - x0, fy = v - y0;
    int ax0 = address(x0, ts[TsAddressU], m->width), ax1 = address((int)((float)x0 + 1), ts[TsAddressU], m->width);
    int ay0 = address(y0, ts[TsAddressV], m->height), ay1 = address((int)((float)y0 + 1), ts[TsAddressV], m->height);
    Vec4 a, b, c, d, o;
    if (rgba)
    {
        a = rgbaTexel(ax0, ay0); b = rgbaTexel(ax1, ay0);
        c = rgbaTexel(ax0, ay1); d = rgbaTexel(ax1, ay1);
    }
    else
    {
        a = texel(ax0, ay0); b = texel(ax1, ay0);
        c = texel(ax0, ay1); d = texel(ax1, ay1);
    }

    for (int k = 0; k < 4; k++)
    {
        o[k] = (a[k] * (1 - fx) + b[k] * fx) * (1 - fy) + (c[k] * (1 - fx) + d[k] * fx) * fy;
    }

    return o;
}


// cid, число описаний вершин, число диапазонов; описания {type, method, usage, usageIndex, sid, offset, stride,
// first, last}; диапазоны {primType, primitiveCount, index {sid, offset, stride}, indexWidth, indexBias}
void PcSvga3d::Draw(const uint32_t* b, uint32_t size)
{
    if (size < 12)
    {
        return;
    }

    uint32_t nDecl = b[1], nRange = b[2];

    if (nDecl > 32 || nRange > 64 || 12 + nDecl * 36 + nRange * 28 > size)
    {
        return;
    }

    draws++;

    // отладка (headless: trace.txt): почему первые отрисовки ничего не дали
    // DIMOBOX_DRAWLOG=N — ещё все отрисовки кадра номер N (после N-го PRESENT): треугольники, пиксели, первая вершина и цвет
    static const uint64_t logFrame = []
    {
        char* v = nullptr;
        size_t len = 0;
        _dupenv_s(&v, &len, "DIMOBOX_DRAWLOG");
        uint64_t n = v ? (uint64_t)std::strtoull(v, nullptr, 10) : 0ull;
        free(v);
        return n;
    }();
    bool debug = pcTrace && (draws <= 12 || (logFrame && presents == logFrame));
    const uint64_t trisBefore = trisOut, pixelsBefore = pixelsOut;
    Vec4 firstPos{}, firstColor{};
    bool havePos = false, haveColor = false;
    auto why = [&](const char* text) { if (debug) std::fprintf(pcTrace, "svga3d draw %llu: %s\n", (unsigned long long)draws, text); };

    auto cit = contexts.find(b[0]);

    if (cit == contexts.end())
    {
        why("no context");
        return;
    }

    Context& ctx = cit->second;
    auto vsIt = ctx.shaders.find((1u << 24) | ctx.vs);
    auto psIt = ctx.shaders.find((2u << 24) | ctx.ps);

    // нет шейдера — фиксированный конвейер D3D (драйвер VMware для Windows передаёт его хосту): см. ниже
    static const Sm3::Shader noShader;
    const bool ffVs = vsIt == ctx.shaders.end(), ffPs = psIt == ctx.shaders.end();
    const Sm3::Shader& vs = ffVs ? noShader : *vsIt->second;
    const Sm3::Shader& ps = ffPs ? noShader : *psIt->second;
    const bool sharedAlpha = !ffPs && !ffVs && Sm3::NeedsSharedAlphaTexture(
        Sm3::AlphaFilterTaps(vs, ps), [&](unsigned s) { return surfaces.count(ctx.ts[s][TsBindTexture]) != 0; });

    Mip* rt = Image(ctx.targets[2].sid, ctx.targets[2].face, ctx.targets[2].mip);
    auto rtIt = surfaces.find(ctx.targets[2].sid);

    if (!rt || rtIt == surfaces.end())
    {
        why("no render target");
        return;
    }

    uint32_t rtFormat = rtIt->second.format;
    uint32_t rtBpp = BytesPerPixel(rtFormat, rtIt->second.flags);

    // цель рисования — только обычные форматы 2 и 4 байта на точку, буфер целиком на месте
    if ((rtBpp != 2 && rtBpp != 4) || Compressed(rtFormat) || rt->pitch < rt->width * rtBpp ||
        rt->data.size() < (size_t)rt->pitch * rt->height)
    {
        why("bad render target format");
        return;
    }
    Mip* zb = Image(ctx.targets[0].sid, ctx.targets[0].face, ctx.targets[0].mip);
    auto zIt = surfaces.find(ctx.targets[0].sid);
    uint32_t zFormat = zIt != surfaces.end() ? zIt->second.format : 0;

    if (zb && (zb->width < rt->width || zb->height < rt->height || zb->pitch < zb->width * (zFormat == 8 ? 2u : 4u) ||
        zb->data.size() < (size_t)zb->pitch * zb->height))
    {
        zb = nullptr;
    }

    drawCtx = &ctx;

    // связь вершинного шейдера с описаниями вершин: вход v# <- (usage, index)
    struct Bind { int reg; int decl; };
    std::vector<Bind> binds;
    const uint32_t* decls = b + 3;

    for (const auto& d : vs.decls)
    {
        if (d.type != 1)
        {
            continue;
        }

        for (uint32_t k = 0; k < nDecl; k++)
        {
            const uint32_t* q = decls + k * 9;

            if (q[2] == d.usage && q[3] == d.index)
            {
                binds.push_back(Bind{ d.reg, (int)k });
                break;
            }
        }
    }

    // выходы VS 3.0 по (usage, index); для старых VS — oD/oT
    struct OutKey { uint32_t key; int reg; };
    std::vector<OutKey> outs;
    int posReg = -1;

    if (vs.major >= 3)
    {
        for (const auto& d : vs.decls)
        {
            if (d.type == 6)
            {
                if (d.usage == 0 && d.index == 0)
                {
                    posReg = d.reg;
                }
                else if (outs.size() < 12)
                {
                    outs.push_back(OutKey{ (uint32_t)d.usage << 4 | d.index, d.reg });
                }
            }
        }
    }
    else
    {
        for (int i = 0; i < 2; i++) outs.push_back(OutKey{ 10u << 4 | (uint32_t)i, 100 + i });
        for (int i = 0; i < 8 && outs.size() < 12; i++) outs.push_back(OutKey{ 5u << 4 | (uint32_t)i, 200 + i });
    }

    // входы пиксельного шейдера: регистр и номер varying
    struct PsIn { int slot; int reg; bool texReg; };
    std::vector<PsIn> psIns;

    auto slotOf = [&](uint32_t key) -> int
    {
        for (size_t i = 0; i < outs.size(); i++)
        {
            if (outs[i].key == key)
            {
                return (int)i;
            }
        }
        return -1;
    };

    // Fixed-function texture bindings are invariant for this draw. Only the
    // selected coordinates and colors are read, often just diffuse color.
    enum { TsColorOp = 2, TsColorArg1 = 3, TsColorArg2 = 4, TsAlphaOp = 5, TsAlphaArg1 = 6, TsAlphaArg2 = 7, TsCoordIndex = 14 };
    struct Stage { uint32_t color, alpha; int coord; };
    Stage stages[8];
    int stageCount = 0;
    if (ffPs)
    {
        unsigned coords = 0;
        bool specular = ctx.rs[7] != 0;
        for (int s = 0; s < 8; ++s)
        {
            const uint32_t* st = ctx.ts[s];
            uint32_t color = st[TsColorOp], alpha = st[TsAlphaOp];
            if (color == 1 || (!color && s)) break;
            bool bound = surfaces.count(st[TsBindTexture]) != 0;
            if (!color && !bound) break;
            int coord = bound ? (int)(st[TsCoordIndex] & 7) : -1;
            if (bound) coords |= 1u << coord;
            for (int arg : { TsColorArg1, TsColorArg2, TsAlphaArg1, TsAlphaArg2 })
                specular |= (st[arg] & 15) == 5;
            stages[stageCount++] = { color ? color : 4, alpha > 1 ? alpha : 3, coord };
        }
        for (int i = 0; i <= (int)specular; ++i)
        {
            int s = slotOf(10u << 4 | (uint32_t)i);
            if (s >= 0) psIns.push_back(PsIn{ s, i, false });
        }
        for (int i = 0; i < 8; ++i)
        {
            if (!(coords & (1u << i))) continue;
            int s = slotOf(5u << 4 | (uint32_t)i);
            if (s >= 0) psIns.push_back(PsIn{ s, i, true });
        }
    }
    else if (ps.major >= 3)
    {
        for (const auto& d : ps.decls)
        {
            if (d.type == 1)
            {
                int s = slotOf((uint32_t)d.usage << 4 | d.index);
                if (s >= 0) psIns.push_back(PsIn{ s, d.reg, false });
            }
        }
    }
    else
    {
        for (int i = 0; i < 2; i++) { int s = slotOf(10u << 4 | (uint32_t)i); if (s >= 0) psIns.push_back(PsIn{ s, i, false }); }
        for (int i = 0; i < 8; i++) { int s = slotOf(5u << 4 | (uint32_t)i); if (s >= 0) psIns.push_back(PsIn{ s, i, true }); }
    }

    float vx = ctx.viewport[0], vy = ctx.viewport[1], vw = ctx.viewport[2], vh = ctx.viewport[3];

    if (vw <= 0 || vh <= 0)
    {
        vx = vy = 0;
        vw = (float)rt->width;
        vh = (float)rt->height;
    }

    // вершина -> выход VS (с кэшем по номеру)
    std::unordered_map<uint32_t, Vtx> cache;

    // фиксированный конвейер, вершина: POSITIONT — уже экранные координаты; POSITION — мир * вид * проекция.
    // Выходы как у старых VS: outs = oD0, oD1, oT0..7. Освещения пока нет: цвет вершины как есть
    float wvp[16];

    if (ffVs)
    {
        auto mul = [](const float* a, const float* m2, float* r)
        {
            for (int i = 0; i < 4; i++)
            {
                for (int j = 0; j < 4; j++)
                {
                    r[i * 4 + j] = a[i * 4] * m2[j] + a[i * 4 + 1] * m2[4 + j] + a[i * 4 + 2] * m2[8 + j] + a[i * 4 + 3] * m2[12 + j];
                }
            }
        };
        float wv[16];

        mul(ctx.transform[1], ctx.transform[2], wv);
        mul(wv, ctx.transform[3], wvp);
    }

    auto ffVertex = [&](uint32_t index) -> Vtx
    {
        Vec4 pos{ 0, 0, 0, 1 }, d0{ 1, 1, 1, 1 }, d1{ 0, 0, 0, 0 }, t[8];
        bool posT = false;

        for (uint32_t k = 0; k < nDecl; k++)
        {
            const uint32_t* q = decls + k * 9;
            auto s = surfaces.find(q[4]);

            if (s == surfaces.end() || s->second.images.empty())
            {
                continue;
            }

            const auto& data = s->second.images[0].data;
            uint64_t at = (uint64_t)q[5] + (uint64_t)index * q[6];

            if (at >= data.size())
            {
                continue;
            }

            Vec4 val = Fetch(q[0], data.data() + at, data.size() - (size_t)at);

            if (q[2] == 0 && q[3] == 0) pos = Vec4{ val.x, val.y, val.z, 1 };
            else if (q[2] == 9 && q[3] == 0) { pos = val; posT = true; }
            else if (q[2] == 10 && q[3] == 0) d0 = val;
            else if (q[2] == 10 && q[3] == 1) d1 = val;
            else if (q[2] == 5 && q[3] < 8) t[q[3]] = val;
        }

        Vtx v;

        if (posT)
        {
            float w = pos.w != 0 ? 1.0f / pos.w : 1.0f;

            v.pos = Vec4{ ((pos.x - vx) / vw * 2 - 1) * w, (1 - (pos.y - vy) / vh * 2) * w, pos.z * w, w };
        }
        else
        {
            v.pos.x = pos.x * wvp[0] + pos.y * wvp[4] + pos.z * wvp[8] + wvp[12];
            v.pos.y = pos.x * wvp[1] + pos.y * wvp[5] + pos.z * wvp[9] + wvp[13];
            v.pos.z = pos.x * wvp[2] + pos.y * wvp[6] + pos.z * wvp[10] + wvp[14];
            v.pos.w = pos.x * wvp[3] + pos.y * wvp[7] + pos.z * wvp[11] + wvp[15];
        }

        v.var[0] = d0;
        v.var[1] = d1;

        for (int i = 0; i < 8; i++)
        {
            v.var[2 + i] = t[i];
        }

        return v;
    };

    // Most fixed-function draws use one texture multiplied by diffuse RGB.
    // The alpha operation and both argument pairs must also match.
    const auto* t0 = ctx.ts[0];
    const bool modulate = stageCount == 1 && stages[0].coord >= 0 && !ctx.rs[7] &&
        stages[0].color == 4 && (stages[0].alpha == 3 || stages[0].alpha == 4) &&
        (!t0[TsColorArg1] || t0[TsColorArg1] == 4) && (!t0[TsColorArg2] || t0[TsColorArg2] == 2) &&
        (!t0[TsAlphaArg1] || t0[TsAlphaArg1] == 4) && (!t0[TsAlphaArg2] || t0[TsAlphaArg2] == 2);

    // фиксированный конвейер, пиксель: стадии текстур (COLOROP/ALPHAOP). Вход: e.v[0], e.v[1] — цвета, e.t[] — координаты
    auto ffPixel = [&](Sm3::Env& e) -> Vec4
    {
        const Vec4 diffuse = e.v[0];
        if (modulate)
        {
            Vec4 t = Sample(0, e.t[stages[0].coord], 0, 0);
            return Vec4{ std::clamp(t.x * diffuse.x, 0.0f, 1.0f), std::clamp(t.y * diffuse.y, 0.0f, 1.0f),
                std::clamp(t.z * diffuse.z, 0.0f, 1.0f),
                std::clamp(stages[0].alpha == 4 ? t.w * diffuse.w : diffuse.w, 0.0f, 1.0f) };
        }
        Vec4 cur = diffuse;

        for (int s = 0; s < stageCount; s++)
        {
            const uint32_t* st = ctx.ts[s];
            const Stage& stage = stages[s];
            uint32_t cop = stage.color, aop = stage.alpha;

            Vec4 tex{ 1, 1, 1, 1 };

            if (stage.coord >= 0)
            {
                tex = Sample(s, e.t[stage.coord], 0, 0);
            }

            auto arg = [&](uint32_t code, uint32_t fallback) -> Vec4
            {
                switch (code ? (code & 15) : fallback)
                {
                case 1: return Vec4{ 1, 1, 1, 1 };
                case 2: return cur;
                case 3: return diffuse;
                case 4: return tex;
                case 5: return e.v[1];
                default: return cur;
                }
            };

            auto combine = [&](uint32_t op, float a, float b, float texA, float curA, float difA) -> float
            {
                switch (op)
                {
                case 2: return a;
                case 3: return b;
                case 4: return a * b;
                case 5: return a + b;
                case 6: return a + b - 0.5f;
                case 7: return a - b;
                case 8: return a * texA + b * (1 - texA);
                case 9: return a * difA + b * (1 - difA);
                case 10: return a * curA + b * (1 - curA);
                case 12: return a * b * 2;
                case 13: return a * b * 4;
                case 16: return a + b * (1 - texA);
                case 17: return (a + b - 0.5f) * 2;
                case 18: return a + b - a * b;
                default: return a * b;
                }
            };

            Vec4 c1 = arg(st[TsColorArg1], 4), c2 = arg(st[TsColorArg2], 2);
            Vec4 a1 = arg(st[TsAlphaArg1], 4), a2 = arg(st[TsAlphaArg2], 2);
            Vec4 out;

            for (int k = 0; k < 3; k++)
            {
                out[k] = std::clamp(combine(cop, c1[k], c2[k], tex.w, cur.w, diffuse.w), 0.0f, 1.0f);
            }

            out.w = std::clamp(combine(aop, a1.w, a2.w, tex.w, cur.w, diffuse.w), 0.0f, 1.0f);
            cur = out;
        }

        if (ctx.rs[7])      // SPECULARENABLE
        {
            for (int k = 0; k < 3; k++)
            {
                cur[k] = std::min(1.0f, cur[k] + e.v[1][k]);
            }
        }

        return cur;
    };

    auto vertex = [&](uint32_t index) -> const Vtx&
    {
        auto f = cache.find(index);

        if (f != cache.end())
        {
            return f->second;
        }

        if (ffVs)
        {
            return cache.emplace(index, ffVertex(index)).first->second;
        }

        Sm3::Env e;
        e.c = ctx.vsConst;
        e.cCount = 256;
        e.ci = ctx.vsInt;
        e.cb = ctx.vsBool;

        for (const auto& bind : binds)
        {
            const uint32_t* q = decls + bind.decl * 9;
            auto s = surfaces.find(q[4]);

            if (bind.reg < 16 && s != surfaces.end() && !s->second.images.empty())
            {
                const auto& data = s->second.images[0].data;
                uint64_t at = (uint64_t)q[5] + (uint64_t)index * q[6];

                if (at < data.size())
                {
                    e.v[bind.reg] = Fetch(q[0], data.data() + at, data.size() - (size_t)at);
                }
            }
        }

        Sm3::Run(vs, e);

        Vtx v;
        v.pos = vs.major >= 3 ? (posReg >= 0 && posReg < 16 ? e.o[posReg] : Vec4{}) : e.oPos;

        if (debug && !havePos)
        {
            firstPos = v.pos;
            havePos = true;
        }

        for (size_t i = 0; i < outs.size(); i++)
        {
            int r = outs[i].reg;
            v.var[i] = r >= 200 ? e.oT[r - 200] : r >= 100 ? e.oD[r - 100] : (r < 16 ? e.o[r] : Vec4{});
        }

        return cache.emplace(index, v).first->second;
    };

    int clipX0 = 0, clipY0 = 0, clipX1 = (int)rt->width, clipY1 = (int)rt->height;

    if (ctx.scissor[2] && ctx.scissor[3])
    {
        clipX0 = std::max(clipX0, (int)ctx.scissor[0]);
        clipY0 = std::max(clipY0, (int)ctx.scissor[1]);
        clipX1 = std::min(clipX1, (int)(ctx.scissor[0] + ctx.scissor[2]));
        clipY1 = std::min(clipY1, (int)(ctx.scissor[1] + ctx.scissor[3]));
    }

    const uint32_t* rs = ctx.rs;
    bool zTest = rs[RsZEnable] != 0 && zb, zWrite = rs[RsZWriteEnable] != 0 && zb;
    bool blend = rs[RsBlendEnable] != 0;
    uint32_t writeMask = rs[RsColorWriteEnable];
    bool readDestination = blend || (writeMask & 15) != 15;
    size_t nvar = outs.size();

    // один треугольник в экранных координатах
    auto raster = [&](const Vtx* tri[3])
    {
        float sx[3], sy[3], sz[3], iw[3];

        for (int k = 0; k < 3; k++)
        {
            const Vec4& p = tri[k]->pos;
            iw[k] = 1.0f / p.w;
            sx[k] = vx + (p.x * iw[k] + 1) * 0.5f * vw;
            sy[k] = vy + (1 - p.y * iw[k]) * 0.5f * vh;
            sz[k] = ctx.zmin + p.z * iw[k] * (ctx.zmax - ctx.zmin);
        }

        float area = (sx[1] - sx[0]) * (sy[2] - sy[0]) - (sx[2] - sx[0]) * (sy[1] - sy[0]);

        if (area == 0 || !std::isfinite(area))
        {
            return;
        }

        trisOut++;
        bool cw = area > 0;
        bool front = rs[RsFrontWinding] == 2 ? !cw : cw;

        if ((rs[RsCullMode] == 2 && front) || (rs[RsCullMode] == 3 && !front))
        {
            return;
        }

        int x0 = std::max(clipX0, (int)std::floor(std::min({ sx[0], sx[1], sx[2] })));
        int x1 = std::min(clipX1 - 1, (int)std::ceil(std::max({ sx[0], sx[1], sx[2] })));
        int y0 = std::max(clipY0, (int)std::floor(std::min({ sy[0], sy[1], sy[2] })));
        int y1 = std::min(clipY1 - 1, (int)std::ceil(std::max({ sy[0], sy[1], sy[2] })));
        float inv = 1.0f / area;

        Sm3::Env e;
        e.c = ctx.psConst;
        e.cCount = 256;
        e.ci = ctx.psInt;
        e.cb = ctx.psBool;
        e.sample = ::Sample;
        if (sharedAlpha)
            e.sample = [](void* user, int, const Vec4& uv, float lod, int mode) {
                return static_cast<PcSvga3d*>(user)->Sample(0, uv, lod, mode);
            };
        e.user = this;
        e.vFace = front ? 1.0f : -1.0f;

        for (int y = y0; y <= y1; y++)
        {
            float py = y + 0.5f;

            for (int x = x0; x <= x1; x++)
            {
                float px = x + 0.5f;
                float w0 = ((sx[1] - px) * (sy[2] - py) - (sx[2] - px) * (sy[1] - py)) * inv;
                float w1 = ((sx[2] - px) * (sy[0] - py) - (sx[0] - px) * (sy[2] - py)) * inv;
                float w2 = 1 - w0 - w1;

                if (w0 < 0 || w1 < 0 || w2 < 0)
                {
                    continue;
                }

                float z = w0 * sz[0] + w1 * sz[1] + w2 * sz[2];
                uint8_t* zp = nullptr;
                float stored = 1;

                if (zWrite || zTest)
                {
                    zp = zb->data.data() + (size_t)y * zb->pitch + (size_t)x * (zFormat == 8 ? 2 : 4);
                }

                if (zTest)
                {
                    if (zFormat == 8)
                    {
                        stored = (zp[0] | (zp[1] << 8)) / 65535.0f;
                    }
                    else
                    {
                        uint32_t d;
                        std::memcpy(&d, zp, 4);
                        stored = zFormat == 9 ? (d >> 8) / 16777215.0f : d / 4294967295.0f;
                    }
                }

                if (zTest && !DepthPass(rs[RsZFunc], z, stored))
                {
                    continue;
                }

                // перспективная интерполяция varying
                float pw = w0 * iw[0] + w1 * iw[1] + w2 * iw[2];
                float k0 = w0 * iw[0] / pw, k1 = w1 * iw[1] / pw, k2 = w2 * iw[2] / pw;

                for (const auto& in : psIns)
                {
                    Vec4 v;

                    for (int c = 0; c < 4; c++)
                    {
                        v[c] = k0 * tri[0]->var[in.slot][c] + k1 * tri[1]->var[in.slot][c] + k2 * tri[2]->var[in.slot][c];
                    }

                    if (in.texReg)
                    {
                        e.t[in.reg] = v;
                    }
                    else if (in.reg < 16)
                    {
                        e.v[in.reg] = v;
                    }
                }

                e.vPos = Vec4{ (float)x, (float)y, z, 1 };
                e.discard = false;
                e.depthWritten = false;
                if (ffPs)
                {
                    e.oC[0] = ffPixel(e);
                }
                else
                {
                    Sm3::Run(ps, e);
                }

                if (e.discard)
                {
                    continue;
                }

                // проверка альфы (ALPHATESTENABLE, ALPHAFUNC, ALPHAREF — число с плавающей точкой)
                if (rs[3] && rs[37])
                {
                    float alphaRef;

                    std::memcpy(&alphaRef, &rs[42], 4);

                    if (!DepthPass(rs[37], std::clamp(e.oC[0].w, 0.0f, 1.0f), alphaRef))
                    {
                        continue;
                    }
                }

                if (e.depthWritten)
                {
                    z = std::clamp(e.oDepth, 0.0f, 1.0f);
                }

                if (zWrite && zp)
                {
                    if (zFormat == 8)
                    {
                        uint16_t d = (uint16_t)(z * 65535.0f);
                        std::memcpy(zp, &d, 2);
                    }
                    else if (zFormat == 9)
                    {
                        uint32_t d;
                        std::memcpy(&d, zp, 4);
                        d = (d & 0xFF) | ((uint32_t)(z * 16777215.0f) << 8);
                        std::memcpy(zp, &d, 4);
                    }
                    else
                    {
                        uint32_t d = (uint32_t)(z * 4294967295.0);
                        std::memcpy(zp, &d, 4);
                    }
                }

                pixelsOut++;
                Vec4 c = e.oC[0];

                if (debug && !haveColor)
                {
                    firstColor = c;
                    haveColor = true;
                }
                uint8_t* dst = rt->data.data() + (size_t)y * rt->pitch + (size_t)x * rtBpp;
                float dr = 0, dg = 0, db = 0, da = 0;

                if (readDestination && rtBpp == 2)
                {
                    uint16_t d = (uint16_t)(dst[0] | (dst[1] << 8));
                    dr = ((d >> 11) & 31) / 31.0f; dg = ((d >> 5) & 63) / 63.0f; db = (d & 31) / 31.0f; da = 1;
                }
                else if (readDestination)
                {
                    db = dst[0] / 255.0f; dg = dst[1] / 255.0f; dr = dst[2] / 255.0f; da = rtFormat == 1 ? 1.0f : dst[3] / 255.0f;
                }

                float r = std::clamp(c.x, 0.0f, 1.0f), g = std::clamp(c.y, 0.0f, 1.0f), bl = std::clamp(c.z, 0.0f, 1.0f), a = std::clamp(c.w, 0.0f, 1.0f);

                if (blend)
                {
                    uint32_t sf = rs[RsSrcBlend], df = rs[RsDstBlend];
                    float out[4];
                    const float src[4] = { r, g, bl, a }, dstc[4] = { dr, dg, db, da };

                    for (int k = 0; k < 4; k++)
                    {
                        float s = src[k] * Blend(sf, src[k], dstc[k], a, da), d = dstc[k] * Blend(df, src[k], dstc[k], a, da);

                        switch (rs[RsBlendEquation])
                        {
                        case 2: out[k] = s - d; break;
                        case 3: out[k] = d - s; break;
                        case 4: out[k] = std::min(src[k], dstc[k]); break;
                        case 5: out[k] = std::max(src[k], dstc[k]); break;
                        default: out[k] = s + d; break;
                        }

                        out[k] = std::clamp(out[k], 0.0f, 1.0f);
                    }

                    r = out[0]; g = out[1]; bl = out[2]; a = out[3];
                }

                if (!(writeMask & 1)) r = dr;
                if (!(writeMask & 2)) g = dg;
                if (!(writeMask & 4)) bl = db;
                if (!(writeMask & 8)) a = da;

                if (rtBpp == 2)
                {
                    uint16_t d = (uint16_t)(((int)(r * 31 + 0.5f) << 11) | ((int)(g * 63 + 0.5f) << 5) | (int)(bl * 31 + 0.5f));
                    dst[0] = (uint8_t)d;
                    dst[1] = (uint8_t)(d >> 8);
                }
                else
                {
                    dst[0] = (uint8_t)(bl * 255 + 0.5f);
                    dst[1] = (uint8_t)(g * 255 + 0.5f);
                    dst[2] = (uint8_t)(r * 255 + 0.5f);
                    dst[3] = (uint8_t)(a * 255 + 0.5f);
                }
            }
        }
    };

    // отсечение треугольника по плоскостям w > eps и z >= 0 (D3D), затем веер
    auto clipped = [&](const Vtx& a, const Vtx& b2, const Vtx& c)
    {
        Vtx poly[9], tmp[9];
        int n = 3;
        poly[0] = a; poly[1] = b2; poly[2] = c;

        for (int plane = 0; plane < 2; plane++)
        {
            auto dist = [&](const Vtx& v) { return plane == 0 ? v.pos.w - 1e-5f : v.pos.z; };
            int m = 0;

            for (int i = 0; i < n && m < 8; i++)
            {
                const Vtx& p = poly[i];
                const Vtx& q = poly[(i + 1) % n];
                float dp = dist(p), dq = dist(q);

                if (dp >= 0)
                {
                    tmp[m++] = p;
                }

                if ((dp >= 0) != (dq >= 0) && m < 9)
                {
                    float t = dp / (dp - dq);
                    Vtx r;

                    for (int k = 0; k < 4; k++)
                    {
                        r.pos[k] = p.pos[k] + (q.pos[k] - p.pos[k]) * t;
                    }

                    for (size_t s = 0; s < nvar; s++)
                    {
                        for (int k = 0; k < 4; k++)
                        {
                            r.var[s][k] = p.var[s][k] + (q.var[s][k] - p.var[s][k]) * t;
                        }
                    }

                    tmp[m++] = r;
                }
            }

            n = m;

            for (int i = 0; i < n; i++)
            {
                poly[i] = tmp[i];
            }

            if (n < 3)
            {
                return;
            }
        }

        for (int i = 1; i + 1 < n; i++)
        {
            const Vtx* tri[3] = { &poly[0], &poly[i], &poly[i + 1] };
            raster(tri);
        }
    };

    const uint32_t* ranges = decls + nDecl * 9;

    if (debug)
    {
        for (uint32_t k = 0; k < nDecl; k++)
        {
            const uint32_t* q = decls + k * 9;
            std::fprintf(pcTrace, "  decl %u: type %u usage %u.%u sid %u off %u stride %u range %u-%u\n", k, q[0], q[2], q[3], q[4], q[5], q[6], q[7], q[8]);
        }

        for (uint32_t r = 0; r < nRange; r++)
        {
            const uint32_t* q = ranges + r * 7;
            std::fprintf(pcTrace, "  range %u: prim %u count %u index sid %u off %u stride %u width %u bias %d\n", r, q[0], q[1], q[2], q[3], q[4], q[5], (int)q[6]);
        }

        for (const auto& d : vs.decls)
        {
            std::fprintf(pcTrace, "  vs decl type %u reg %u usage %u.%u\n", d.type, d.reg, d.usage, d.index);
        }

        for (uint32_t i = 0; i < 3; i++)
        {
            const Vtx& v = vertex(i + (nRange ? (uint32_t)(int32_t)ranges[6] : 0));
            std::fprintf(pcTrace, "  vtx %u pos %g %g %g %g\n", i, v.pos.x, v.pos.y, v.pos.z, v.pos.w);
        }
    }

    for (uint32_t r = 0; r < nRange; r++)
    {
        const uint32_t* q = ranges + r * 7;
        uint32_t type = q[0], count = q[1], isid = q[2], ioff = q[3], width = q[5];
        int32_t bias = (int32_t)q[6];
        auto is = surfaces.find(isid);
        const std::vector<uint8_t>* idata = is != surfaces.end() && !is->second.images.empty() ? &is->second.images[0].data : nullptr;

        auto index = [&](uint32_t i) -> uint32_t
        {
            uint32_t v = i;

            if (idata && (width == 2 || width == 4))
            {
                uint64_t at = (uint64_t)ioff + (uint64_t)i * width;

                if (at + width <= idata->size())
                {
                    v = width == 2 ? (uint32_t)((*idata)[at] | ((*idata)[at + 1] << 8)) : 0;

                    if (width == 4)
                    {
                        std::memcpy(&v, idata->data() + at, 4);
                    }
                }
            }

            return (uint32_t)((int64_t)v + bias);
        };

        // 1 список треугольников, 5 полоса, 6 веер (точки и линии пока не рисуются)
        for (uint32_t p = 0; p < count && p < 4000000; p++)
        {
            uint32_t i0, i1, i2;

            if (type == 1) { i0 = p * 3; i1 = p * 3 + 1; i2 = p * 3 + 2; }
            else if (type == 5) { i0 = p; i1 = (p & 1) ? p + 2 : p + 1; i2 = (p & 1) ? p + 1 : p + 2; }
            else if (type == 6) { i0 = 0; i1 = p + 1; i2 = p + 2; }
            else break;

            // unordered_map rehash preserves references to cached vertices.
            const Vtx& a = vertex(index(i0));
            const Vtx& b2 = vertex(index(i1));
            const Vtx& c = vertex(index(i2));
            auto inside = [](const Vtx& v) { return v.pos.w >= 1e-5f && v.pos.z >= 0; };
            if (inside(a) && inside(b2) && inside(c))
            {
                const Vtx* tri[] = { &a, &b2, &c };
                raster(tri);
            }
            else clipped(a, b2, c);
        }
    }

    drawCtx = nullptr;

    if (debug)
    {
        std::fprintf(pcTrace, "svga3d draw %llu: rt %ux%u fmt %u, vs %d.%d (%zu instr) ps %d.%d (%zu instr), binds %zu outs %zu psIns %zu, "
            "tris %llu px %llu, vp %.0f,%.0f %.0fx%.0f\n", (unsigned long long)draws, rt->width, rt->height, rtFormat, vs.major, vs.minor,
            vs.code.size(), ps.major, ps.minor, ps.code.size(), binds.size(), outs.size(), psIns.size(),
            (unsigned long long)(trisOut - trisBefore), (unsigned long long)(pixelsOut - pixelsBefore), vx, vy, vw, vh);
        std::fprintf(pcTrace, "svga3d draw %llu: pos0 %g %g %g %g color0 %g %g %g %g\n", (unsigned long long)draws,
            firstPos.x, firstPos.y, firstPos.z, firstPos.w, firstColor.x, firstColor.y, firstColor.z, firstColor.w);
    }
}
