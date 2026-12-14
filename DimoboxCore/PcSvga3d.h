#pragma once

#include <cstdint>
#include <unordered_map>
#include <vector>
#include <memory>
#include "PcSm3.h"

class PcVmsvga;


// SVGA3D (VGPU9) — исполнитель 3D-команд VMware SVGA II на хосте. Команды и структуры — по svga3d_cmd.h
// (VMware, MIT). Сейчас: поверхности в памяти хоста, обмен с памятью гостя (SURFACE_DMA), очистка, копирование,
// вывод на экран (PRESENT, BLIT_SURFACE_TO_SCREEN). Шейдеры и треугольники — следующий шаг
class PcSvga3d
{

public:

    explicit PcSvga3d(PcVmsvga& device) : dev(device) {}

    void Reset();

    // одна 3D-команда: номер и тело (size байт)
    void Command(uint32_t id, const uint32_t* body, uint32_t size);

    // счётчики для отладки
    uint64_t draws = 0, clears = 0, dmas = 0, presents = 0, trisOut = 0, pixelsOut = 0;
    uint64_t nsCommand = 0, nsDraw = 0, nsSync = 0, nsDma = 0, compiled = 0, syncs = 0;

private:

    PcVmsvga& dev;

    struct Mip
    {
        uint32_t width = 0, height = 0, depth = 0;
        uint32_t pitch = 0;             // байт на строку (для сжатых форматов — на строку блоков)
        std::vector<uint8_t> data;
        bool glNewer = false;           // эта грань и уровень новее на видеокарте хоста
    };

    struct Surface
    {
        uint32_t format = 0, flags = 0;
        uint32_t mips = 0;              // уровней на грань
        std::vector<Mip> images;        // грань * mips + уровень

        // копия на видеокарте хоста (PcSvga3dGl.cpp)
        uint32_t glTex = 0, glBuf = 0, glTarget = 0;
        std::vector<uint8_t> imgDirty, glCreated;
        bool anyDirty = true;
        uint64_t dirtyLo = ~0ull, dirtyHi = 0;
        int sMin = -1, sMag = -1, sU = -1, sV = -1, sW = -1;
    };

    struct Target
    {
        uint32_t sid = 0xFFFFFFFFu, face = 0, mip = 0;
    };

    struct Context
    {
        Target targets[10];             // 0 глубина, 1 трафарет, 2.. цвет
        uint32_t rs[256] = {};          // состояния отрисовки SVGA3D_RS_*
        uint32_t ts[16][32] = {};       // состояния текстур по стадиям
        float viewport[4] = { 0, 0, 0, 0 };
        float zmin = 0, zmax = 1;
        uint32_t scissor[4] = { 0, 0, 0, 0 };
        float transform[16][16];        // SETTRANSFORM: 1 мир, 2 вид, 3 проекция (фиксированный конвейер)
        Context()
        {
            for (auto& m : transform)
            {
                for (int i = 0; i < 16; i++)
                {
                    m[i] = (i % 5 == 0) ? 1.0f : 0.0f;
                }
            }
        }
        uint32_t vs = 0xFFFFFFFFu, ps = 0xFFFFFFFFu;
        Sm3::Vec4 vsConst[256], psConst[256];
        uint64_t constGen = 0;          // растёт при каждой записи констант
        int vsInt[16][4] = {}, psInt[16][4] = {};
        bool vsBool[16] = {}, psBool[16] = {};
        std::unordered_map<uint32_t, std::shared_ptr<Sm3::Shader>> shaders;   // (тип << 24) | shid
    };

    std::unordered_map<uint32_t, Surface> surfaces;
    std::unordered_map<uint32_t, Context> contexts;

    Mip* Image(uint32_t sid, uint32_t face, uint32_t mip);

    static uint32_t BytesPerPixel(uint32_t format, uint32_t flags);
    static bool Compressed(uint32_t format);

    void DefineSurface(const uint32_t* b, uint32_t size);
    void SurfaceDma(const uint32_t* b, uint32_t size);
    void SurfaceCopy(const uint32_t* b, uint32_t size);
    void Clear(const uint32_t* b, uint32_t size);
    void ToScreen(const Mip& src, int32_t sx, int32_t sy, int32_t dx, int32_t dy, int32_t w, int32_t h, uint32_t format);

    // ---- отрисовка (PcSvga3dDraw.cpp) ----
    void Draw(const uint32_t* b, uint32_t size);

    // ---- видеокарта хоста (PcSvga3dGl.cpp) ----
    struct Gl;
    std::shared_ptr<Gl> gl;
    int glState = 0;                    // 0 — не пробовали, 1 — работает, -1 — нет (программный растеризатор)
    using GlProgramPtr = void*;

    bool GlOn();
    void GlResetObjects();
    void GlForget(Surface& s);
    void GlMarkDirty(uint32_t sid, uint32_t face, uint32_t mip, uint64_t lo, uint64_t hi);
    void GlSync(uint32_t sid);
    bool GlClear(const uint32_t* b, uint32_t size);
    void GlDraw(const uint32_t* b, uint32_t size);
    bool GlBlit(uint32_t ssid, uint32_t sface, uint32_t smip, uint32_t dsid, uint32_t dface, uint32_t dmip,
        int sx, int sy, int sw, int sh, int dx, int dy, int dw, int dh, bool linear);
    void GlBufferReady(Surface& s);
    void GlTextureReady(Surface& s);
    bool GlBindTargets(Context& ctx, uint32_t& width, uint32_t& height);
    GlProgramPtr GlGetProgram(Context& ctx);

public:

    // выборка текстуры для шейдера (контекст рисования — в drawCtx)
    Sm3::Vec4 Sample(int sampler, const Sm3::Vec4& coord, float lod, int mode);

private:

    Context* drawCtx = nullptr;
};
