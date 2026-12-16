#include "PcDesktopGpu.h"
#include <algorithm>

bool PcDesktopGpu::Render(int w, int h)
{
    if (w <= 0 || h <= 0 || vertices.empty() || vertices.size() % 3 || vertices.size() > 12288) return false;
    int rw = std::min(w, 1280), rh = std::min(h, 768);
    auto cmd = [&](uint32_t id, std::initializer_list<uint32_t> body)
    { renderer.Command(id, body.begin(), (uint32_t)body.size() * 4); };
    if (width != rw || height != rh)
    {
        renderer.Reset(); width = rw; height = rh;
        pixels.assign((size_t)width * height, 0);
        cmd(1040, { 1, 0, 2, 1, 0, 0, 0, 0, 0, (uint32_t)width, (uint32_t)height, 1 });
        cmd(1045, { 7 });
        cmd(1050, { 7, 2, 1, 0, 0 });
        cmd(1055, { 7, 0, 0, (uint32_t)width, (uint32_t)height });
        cmd(1049, { 7, 35, 1 }); // CULL_NONE: порядок граней выбирает приложение.
    }
    auto original = vertices;
    for (auto& v : vertices) { v.x *= (float)width / w; v.y *= (float)height / h; }
    uint32_t bytes = (uint32_t)(vertices.size() * sizeof(Vertex));
    cmd(1040, { 2, 1u << 4, 37, 1, 0, 0, 0, 0, 0, bytes, 1, 1 });
    uint32_t depth; float one = 1; std::memcpy(&depth, &one, 4);
    cmd(1057, { 7, 1, 0xFF101D30u, depth, 0 });
    cmd(1044, { 0, 0, bytes, 2, 0, 0, 1, 0, 0, 0, bytes, 1, 1, 0, 0, 0 });
    cmd(1063, { 7, 2, 1,
        3, 0, 9, 0, 2, 0, 20, 0, 0,
        4, 0, 10, 0, 2, 16, 20, 0, 0,
        1, (uint32_t)vertices.size() / 3, 0xFFFFFFFFu, 0, 0, 0, 0 });
    cmd(1058, { 1, 0, 0, (uint32_t)width, (uint32_t)height, 0, 0 });
    cmd(1041, { 2 });
    vertices = std::move(original);
    return renderer.trisOut > 0;
}
