// g++ -std=c++20 -IDimoboxCore tools/test/d3d9_shaders.cpp DimoboxCore/PcSm3.cpp -o shaders
#include <cstddef>
#include <cstdio>
#include "PcSm3.h"
#include "PcSm3Filter.h"

#define CHECK(expr) do { if (!(expr)) { std::fprintf(stderr, "line %d: %s\n", __LINE__, #expr); return 1; } } while (0)

static Sm3::Vec4 Sample(void*, int stage, const Sm3::Vec4& uv, float, int)
{
    return {uv.x, uv.y, float(stage), 1.0f};
}

int main()
{
    // The fallback is reserved for an incomplete symmetric alpha filter.
    // In particular, never reinterpret a complete multi-texture material.
    for (unsigned taps : {3u, 5u})
    {
        Sm3::Shader vs, ps;
        vs.major = 1; vs.minor = 1;
        ps.major = 1; ps.minor = 4; ps.pixel = true;
        ps.code.resize(2*taps);
        vs.code.resize(taps);
        for (unsigned n = 0; n < taps; ++n)
        {
            auto& coord = vs.code[n];
            coord.op = n ? 2 : 1;
            coord.hasDst = true;
            coord.dst.type = 6;
            coord.dst.reg = n;
            coord.srcCount = n ? 2 : 1;
            coord.src[0].reg = 3;
            coord.src[1].type = 2;
            coord.src[1].reg = 10 + (n+1)/2;
            coord.src[1].modifier = n%2 ? 0 : 1;
            auto& sample = ps.code[n];
            sample.op = 66;
            sample.hasDst = true;
            sample.dst.reg = n;
            sample.srcCount = 1;
            sample.src[0].type = 3;
            sample.src[0].reg = n;
            auto& blend = ps.code[taps+n];
            blend.op = n ? 4 : 5;
            blend.hasDst = true;
            blend.dst.modifier = 1;
            blend.srcCount = n ? 3 : 2;
            blend.src[0].reg = n;
            blend.src[0].swizzle = 0xff;
            blend.src[1].type = 2;
            blend.src[2].swizzle = 0;
        }
        CHECK(Sm3::AlphaFilterTaps(vs,ps) == taps);
        CHECK(Sm3::NeedsSharedAlphaTexture(taps, [](unsigned i){return i == 0;}));
        CHECK(!Sm3::NeedsSharedAlphaTexture(taps, [](unsigned){return true;}));
        CHECK(!Sm3::NeedsSharedAlphaTexture(taps, [](unsigned i){return i != 0;}));
        vs.code[2].src[1].modifier = 0;
        CHECK(Sm3::AlphaFilterTaps(vs,ps) == 0);
        vs.code[2].src[1].modifier = 1;
        ps.code.back().src[0].swizzle = 0xe4;
        CHECK(Sm3::AlphaFilterTaps(vs,ps) == 0);
        ps.code.back().src[0].swizzle = 0xff;
        ps.code.push_back(ps.code.front());
        CHECK(Sm3::AlphaFilterTaps(vs,ps) == 0);
    }
    std::puts("3- and 5-tap alpha filter tests passed");

    Sm3::Shader s;
    Sm3::Env env{};
    env.sample = Sample;
    env.t[1] = {0.5f, 0.25f, 1, 1};
    env.t[2] = {2, 4, 8, 1};

    // ps_1_1: tex t1 / mov r0, t1
    const uint32_t ps11[] = {0xFFFF0101, 66, 0xB00F0001, 1, 0x800F0000, 0xB0E40001, 0xFFFF};
    CHECK(s.Parse(ps11, sizeof(ps11) / 4));
    Sm3::Run(s, env);
    CHECK(env.oC[0].x == 0.5f && env.oC[0].y == 0.25f && env.oC[0].z == 1 && env.oC[0].w == 1);

    // ps_1_4: texcrd r1.xyz, t2 / phase / texld r3, r1_dz / mov r0, r3
    const uint32_t ps14[] = {0xFFFF0104, 64, 0x80070001, 0xB0E40002, 0xFFFD,
        66, 0x800F0003, 0x89E40001, 1, 0x800F0000, 0x80E40003, 0xFFFF};
    CHECK(s.Parse(ps14, sizeof(ps14) / 4));
    Sm3::Run(s, env);
    CHECK(env.oC[0].x == 0.25f && env.oC[0].y == 0.5f && env.oC[0].z == 3 && env.oC[0].w == 1);

    // texkill t1 uses a destination token. Its write mask must not swizzle out y.
    const uint32_t kill[] = {0xFFFF0200, 0x01000041, 0xB00F0001, 0xFFFF};
    CHECK(s.Parse(kill, sizeof(kill) / 4));
    env.t[1] = {1, -1, 1, 1};
    Sm3::Run(s, env);
    CHECK(env.discard);

    // Reusing the shader object must not carry a local def c0 into the next program.
    const uint32_t def[] = {0xFFFF0200, 0x05000051, 0xA00F0000, 0x3F800000, 0, 0, 0, 0xFFFF};
    CHECK(s.Parse(def, sizeof(def) / 4) && s.defF.size() == 1);
    const uint32_t grad[] = {0xFFFF0300, 0x0500005D, 0x800F0000, 0x80E40001,
        0xA0E40800, 0x80E40002, 0x80E40003, 0xFFFF};
    CHECK(s.Parse(grad, sizeof(grad) / 4) && s.defF.empty());
    CHECK(s.code.size() == 1 && s.code[0].srcCount == 4);
    CHECK(s.code[0].src[2].reg == 2 && s.code[0].src[3].reg == 3);

    // (!p0.x) texldd r0, v0, s2, r2, r3 / mov oC0, r0
    const uint32_t pred[] = {0xFFFF0300, 0x1600005D, 0x800F0000, 0xBD001000, 0x90E40000,
        0xA0E40802, 0x80E40002, 0x80E40003, 0x02000001, 0x800F0800, 0x80E40000, 0xFFFF};
    CHECK(s.Parse(pred, sizeof(pred) / 4));
    CHECK(s.code.size() == 2 && s.code[0].srcCount == 4 && s.code[0].predicated);
    CHECK(s.code[0].src[2].reg == 2 && s.code[0].src[3].reg == 3);
    env.discard = false;
    env.v[0] = {0.75f, 0.125f, 1, 1};
    Sm3::Run(s, env);
    CHECK(env.oC[0].x == 0.75f && env.oC[0].y == 0.125f && env.oC[0].z == 2 && env.oC[0].w == 1);
    std::puts("D3D9 shader tests passed");
    return 0;
}
