#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <utility>
#include <vector>

#include "PcGpu3d.h"

class PcMachine;


// virtio-gpu (PCI 1AF4:1050, virtio 1.0 «modern»): видеокарта виртуальных машин, драйвер встроен в Linux
// (virtio_gpu, DRM/KMS — любое разрешение, курсор). Пока 2D: ресурсы в памяти хоста, копирование из памяти гостя
// (TRANSFER_TO_HOST_2D), вывод (SET_SCANOUT, RESOURCE_FLUSH), аппаратный курсор. 3D — virgl (OpenGL гостя через Mesa):
// если на хосте есть virglrenderer (PcGpu3d), устройство сообщает VIRTIO_GPU_F_VIRGL, наборы возможностей и принимает
// контексты, 3D-ресурсы и потоки команд; кадр для экрана читается из текстуры хоста. Vulkan (venus) — следующий шаг.
// Ставится второй картой рядом со стандартной VGA (текст BIOS и загрузчик).
class PcVirtioGpu
{

public:

    explicit PcVirtioGpu(PcMachine& machine) : m(machine) {}

    bool enabled = false;

    static const uint32_t Base = 0xFE000000;     // BAR0: регистры virtio (16 КБ)
    static const uint32_t Size = 0x4000;
    static const int Devfn = 0x40;               // слот PCI 8
    static const int Irq = 11;

    void Reset();

    uint32_t Read(uint32_t offset, int bytes);
    void Write(uint32_t offset, uint32_t value, int bytes);

    // драйвер гостя назначил кадр
    bool Displaying() const;

    void Render(uint32_t* pixels, int& width, int& height) const;

    // разрешение, которое видит гость (GET_DISPLAY_INFO)
    uint32_t displayWidth = 1024;
    uint32_t displayHeight = 768;

    uint64_t commands = 0;

    // 3D включено настройкой (virgl, если библиотека запустится)
    bool want3d = true;

    // отладка (dimocli): библиотека 3D есть, драйвер принял VIRGL, команды 3D, контексты
    bool Has3d() const { return gpu3d != nullptr; }
    bool Active3d() const { return Virgl(); }
    uint64_t commands3d = 0;
    uint32_t contexts3d = 0;


private:

    PcMachine& m;

    // общая конфигурация virtio (байты как в спецификации) и очереди
    uint32_t deviceFeatureSelect = 0;
    uint32_t driverFeatureSelect = 0;
    uint64_t driverFeatures = 0;
    uint16_t msixConfig = 0xFFFF;
    uint8_t status = 0;
    uint8_t generation = 0;
    uint16_t queueSelect = 0;
    uint8_t isr = 0;

    struct Queue
    {
        uint16_t size = 256;
        uint16_t msix = 0xFFFF;
        uint16_t enable = 0;
        uint64_t desc = 0, avail = 0, used = 0;
        uint16_t lastAvail = 0;
    };

    Queue queues[2];

    struct Resource
    {
        uint32_t format = 0;
        uint32_t width = 0, height = 0;
        std::vector<uint32_t> pixels;                               // XRGB
        std::vector<std::pair<uint64_t, uint32_t>> backing;         // адрес, длина
    };

    std::map<uint32_t, Resource> resources;

    // 3D (virgl): библиотека хоста; активно, если драйвер принял VIRTIO_GPU_F_VIRGL
    std::unique_ptr<PcGpu3d> gpu3d;
    bool Virgl() const { return gpu3d && (driverFeatures & 1); }

    // память гостя -> куски хоста (nullptr при адресе вне ОЗУ)
    bool HostIov(const std::vector<std::pair<uint64_t, uint32_t>>& list, PcGpu3d::Iov& out);

    // кадр ресурса из текстуры хоста -> Resource::pixels (XRGB)
    void ReadBack(uint32_t id, Resource& r);

    uint32_t scanoutResource = 0;
    uint32_t scanoutX = 0, scanoutY = 0, scanoutW = 0, scanoutH = 0;

    uint32_t cursorResource = 0;
    int cursorX = 0, cursorY = 0, cursorHotX = 0, cursorHotY = 0;

    uint32_t ReadCommon(uint32_t offset);
    void WriteCommon(uint32_t offset, uint32_t value, int bytes);
    void ProcessQueue(int index);

    // один запрос: request — данные гостя, response — ответ (длина ответа)
    uint32_t Command(const std::vector<uint8_t>& request, std::vector<uint8_t>& response);

    void ReadBacking(const Resource& r, uint64_t offset, uint8_t* out, uint32_t length);
};
