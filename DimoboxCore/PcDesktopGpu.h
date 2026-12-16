#pragma once
#include "PcSvga3d.h"
#include <cstring>

// Изолированный контекст того же SVGA3D, который использует видеокарта Dimobox GPU.
// Не занимает поверхности и память видеокарты работающего гостя.
class PcDesktopGpu : private PcSvga3dHost
{
public:
    struct Vertex { float x, y, z, rhw; uint32_t color; };
    std::vector<Vertex> vertices;
    std::vector<uint32_t> pixels;
    int width = 0, height = 0;
    PcDesktopGpu() : renderer(*this) {}
    ~PcDesktopGpu() { renderer.Reset(); }
    bool Render(int w, int h);
    uint64_t Triangles() const { return renderer.trisOut; }

private:
    PcSvga3d renderer;
    std::recursive_mutex mutex;
    bool Svga3dRead(uint32_t, uint32_t offset, void* out, uint32_t bytes) override
    {
        size_t size = vertices.size() * sizeof(Vertex);
        if (offset > size || bytes > size - offset) return false;
        std::memcpy(out, reinterpret_cast<const uint8_t*>(vertices.data()) + offset, bytes);
        return true;
    }
    bool Svga3dWrite(uint32_t, uint32_t, const void*, uint32_t) override { return false; }
    bool Svga3dScreen(Screen& out) override
    {
        out.base = reinterpret_cast<uint8_t*>(pixels.data());
        out.pitch = (size_t)width * 4; out.width = width; out.height = height;
        return !pixels.empty();
    }
    std::recursive_mutex& Svga3dScreenLock() override { return mutex; }
};
