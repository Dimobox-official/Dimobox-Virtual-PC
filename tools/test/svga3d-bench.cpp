// Standalone software rasterizer benchmark. See run-svga3d-bench.ps1.
// The temporary test header exposes the draw state to this fixture only.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <random>
#include "PcSvga3d.h"
#include "helpers.inc"

namespace
{
    class Host final : public PcSvga3dHost
    {
    public:
        bool Svga3dRead(uint32_t, uint32_t, void*, uint32_t) override { return false; }
        bool Svga3dWrite(uint32_t, uint32_t, const void*, uint32_t) override { return false; }
        bool Svga3dScreen(Screen&) override { return false; }
        std::recursive_mutex& Svga3dScreenLock() override { return lock; }

    private:
        std::recursive_mutex lock;
    };

    struct Vertex
    {
        float x, y, z, rhw;
        uint32_t diffuse, specular;
        float u, v;
    };
    static_assert(sizeof(Vertex) == 32);

    class Scene
    {
        Host host;
        PcSvga3d gpu{ host };

        PcSvga3d::Mip& Surface(int id, uint32_t w, uint32_t h, int format)
        {
            auto& s = gpu.surfaces[id];
            s.format = format;
            s.mips = 1;
            s.images.resize(1);
            auto& m = s.images.front();
            m.width = w;
            m.height = h;
            m.depth = 1;
            bool block = gpu.Compressed(format);
            m.pitch = (block ? (w + 3) / 4 : w) * gpu.BytesPerPixel(format, 0);
            m.bytes = m.pitch * (block ? (h + 3) / 4 : h);
            m.Alloc();
            return m;
        }

    public:
        Scene(unsigned seed, int kind, bool random)
        {
            std::mt19937 rng(seed);
            uint32_t width = random ? 47 : 640, height = random ? 33 : 360;
            auto& c = gpu.contexts[7];
            c.targets[2].sid = 1;
            c.rs[47] = random ? rng() % 16 : 15;
            c.rs[35] = 1;
            c.rs[7] = random ? rng() % 2 : 0;
            c.rs[5] = random ? rng() % 2 : 0;
            c.rs[32] = rng() % 12;
            c.rs[33] = rng() % 12;
            c.rs[34] = rng() % 6;
            if (random)
            {
                c.targets[0].sid = 4;
                c.rs[1] = rng() % 2;
                c.rs[2] = rng() % 2;
                c.rs[36] = rng() % 9;
                auto& z = Surface(4, width, height, 7 + rng() % 3);
                for (auto& d : z.data) d = uint8_t(rng());
            }
            auto& rt = Surface(1, width, height, random ? 1 + rng() % 3 : 2);
            for (auto& d : rt.data) d = uint8_t(rng());

            float a = random ? -2.25f : 0, b = random ? 3.5f : 1;
            Vertex v[4] = {
                { 0, 0, 0.2f, 1, 0xffe05532, 0x44321106, a, a },
                { float(width), 0, 0.6f, 1, 0xff68acf0, 0x3d152021, b, a },
                { 0, float(height), 0.4f, 1, 0xff16986e, 0x5d103023, a, b },
                { float(width), float(height), 0.8f, 1, 0xff4a5b6c, 0x5e120a11, b, b },
            };
            if (random)
            {
                for (auto& p : v)
                {
                    p.x += int(rng() % 25) - 12;
                    p.y += int(rng() % 25) - 12;
                    p.rhw = float(1 + rng() % 12) / 6;
                    p.z = (int(rng() % 10) - 2) * 0.1f;
                }
            }
            auto& vb = Surface(2, sizeof(v), 1, 37);
            std::memcpy(vb.data.data(), v, sizeof(v));

            if (!kind && !random) return;
            constexpr int formats[] = { 1, 2, 3, 4, 5, 6, 11, 13, 14, 15, 16, 17, 18, 19, 32 };
            int format = random ? formats[rng() % 15] : kind == 3 ? 19 : 2;
            uint32_t h = random ? 1 + rng() % 29 : 128;
            uint32_t w = random ? 1 + rng() % 37 : 128;
            auto& texture = Surface(3, w, h, format);
            for (auto& d : texture.data) d = uint8_t(rng());
            uint32_t stages = random ? rng() % 4 : 1;
            for (uint32_t stage = 0; stage < stages; ++stage)
            {
                auto& s = c.ts[stage];
                s[1] = 3;
                s[8] = random ? rng() % 7 : 1;
                s[9] = random ? rng() % 7 : 1;
                s[11] = random ? 1 + rng() % 2 : kind == 1 ? 1 : 2;
                s[14] = 4;
                if (random)
                {
                    s[2] = rng() % 19;
                    s[5] = rng() % 19;
                    for (int arg : { 3, 4, 6, 7 }) s[arg] = rng() % 6;
                }
            }
        }

        void Draw()
        {
            static const uint32_t draw[] = {
                7, 4, 1,
                3, 0, 9, 0, 2, 0, 32, 0, 0,
                4, 0, 10, 0, 2, 16, 32, 0, 0,
                4, 0, 10, 1, 2, 20, 32, 0, 0,
                1, 0, 5, 4, 2, 24, 32, 0, 0,
                5, 2, 0xffffffff, 0, 0, 0, 0
            };
            gpu.Draw(draw, sizeof(draw));
        }

        uint64_t Pixels() const { return gpu.pixelsOut; }

        uint64_t Hash() const
        {
            uint64_t x = Pixels();
            for (int sid : { 1, 4 })
                if (gpu.surfaces.count(sid))
                    for (auto c : gpu.surfaces.at(sid).images.front().data) x = (x ^ c) * 1099511628211ULL;
            return x;
        }
    };
}

int main(int argc, char** argv)
{
    if (argc == 2 && std::strcmp(argv[1], "--check") == 0)
    {
        for (int i = 1; i <= 2000; ++i)
        {
            Scene test(i, i % 4, true);
            test.Draw();
            std::printf("%d %016llx\n", i, (unsigned long long)test.Hash());
        }
        return 0;
    }
    for (int k = 0; k < 4; ++k)
    {
        Scene test(123, k, false);
        test.Draw();
        double times[9];
        for (auto& ms : times)
        {
            auto start = std::chrono::steady_clock::now();
            test.Draw();
            ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        }
        std::sort(std::begin(times), std::end(times));
        std::printf("%d %016llx px=%llu ms=%.3f\n", k, (unsigned long long)test.Hash(),
            (unsigned long long)test.Pixels() / 10, times[4]);
    }
}
