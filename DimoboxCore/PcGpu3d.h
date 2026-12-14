#pragma once

#include <cstdint>
#include <memory>
#include <utility>
#include <vector>


// 3D для virtio-gpu (virgl: OpenGL гостя Linux через Mesa) — интерфейс к библиотеке на хосте (PcVirgl.cpp,
// virglrenderer). Все вызовы — из потока машины: у него свой контекст GL/GLES хоста.
class PcGpu3d
{

public:

    virtual ~PcGpu3d() = default;

    // кусок памяти гостя для ресурса: указатель хоста и длина
    using Iov = std::vector<std::pair<void*, size_t>>;

    struct Box
    {
        uint32_t x = 0, y = 0, z = 0, w = 0, h = 0, d = 0;
    };

    struct ResourceArgs
    {
        uint32_t handle = 0, target = 0, format = 0, bind = 0, width = 0, height = 0, depth = 1;
        uint32_t arraySize = 1, lastLevel = 0, samples = 0, flags = 0;
    };

    // наборы возможностей (capsets) для GET_CAPSET_INFO / GET_CAPSET
    virtual uint32_t CapsetCount() = 0;
    virtual bool CapsetInfo(uint32_t index, uint32_t& id, uint32_t& maxVersion, uint32_t& maxSize) = 0;
    virtual bool Capset(uint32_t id, uint32_t version, std::vector<uint8_t>& out) = 0;

    virtual bool ContextCreate(uint32_t ctx, const char* name, uint32_t nameLength) = 0;
    virtual void ContextDestroy(uint32_t ctx) = 0;
    virtual void ContextAttach(uint32_t ctx, uint32_t resource) = 0;
    virtual void ContextDetach(uint32_t ctx, uint32_t resource) = 0;

    virtual bool ResourceCreate(const ResourceArgs& args) = 0;
    virtual void ResourceUnref(uint32_t resource) = 0;
    virtual bool AttachBacking(uint32_t resource, const Iov& iov) = 0;
    virtual void DetachBacking(uint32_t resource) = 0;

    virtual bool TransferToHost(uint32_t resource, uint32_t ctx, uint32_t level, uint32_t stride, uint32_t layerStride,
        const Box& box, uint64_t offset) = 0;
    virtual bool TransferFromHost(uint32_t resource, uint32_t ctx, uint32_t level, uint32_t stride, uint32_t layerStride,
        const Box& box, uint64_t offset) = 0;

    // поток команд virgl (SUBMIT_3D), длина в байтах
    virtual bool Submit(uint32_t ctx, const uint8_t* data, uint32_t bytes) = 0;

    // дождаться выполнения всего отправленного (ответ на запрос с забором)
    virtual void Finish(uint64_t fence, uint32_t ctx) = 0;

    // прочитать кадр ресурса (B8G8R8A8/X8 -> XRGB) для вывода на экран
    virtual bool ReadPixels(uint32_t resource, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t* out) = 0;
};


// библиотека 3D на этом хосте (nullptr — нет: сборка без virglrenderer или GL/GLES не запустился)
std::unique_ptr<PcGpu3d> PcCreateGpu3d();

// контекст GL/GLES хоста для SVGA3D: сделать текущим в этом потоке (false — нет: сборка без GL или драйвер не дал контекст)
bool PcHostGlUse();
