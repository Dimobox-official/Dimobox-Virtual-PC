#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <vector>

class PcMachine;
class PcState;


// 3dfx Voodoo Graphics (SST-1, PCI 121A:0001): отдельная 3D-карта рядом с обычной VGA, как в 1996-1998.
// BAR0 — 16 МБ: 000000-3FFFFF регистры (чип по битам 10..13: FBI/TMU, 0 — все), 400000-7FFFFF линейный кадр (LFB),
// 800000-FFFFFF запись текстур. Программный растеризатор: Гуро, Z/W-буфер, текстуры (точечная и билинейная
// фильтрация, перспектива, мип-уровни, палитра/NCC), сложение цветов (fbzColorPath, textureMode), альфа-тест и
// смешение, туман, chroma key, fastfill, swapbuffer. Когда fbiInit0 бит 0 = 1, экран показывает передний буфер
// Voodoo вместо VGA (как кабель-«прокладка» настоящей карты). Регистры — как в документации SST-1 / MAME.
class PcVoodoo
{

public:

    explicit PcVoodoo(PcMachine& machine);
    ~PcVoodoo();

    bool enabled = false;

    static const uint32_t DefaultBar = 0xF8000000;
    static const uint32_t BarSize = 0x1000000;
    static const int Devfn = 0x38;         // слот PCI 7

    void Reset();

    // смещение внутри BAR0
    uint32_t Read32(uint32_t offset);
    uint32_t ReadInner(uint32_t offset);
    void Write32(uint32_t offset, uint32_t value);
    uint8_t Read8(uint32_t offset);
    void Write8(uint32_t offset, uint8_t value);

    // экран показывает Voodoo (fbiInit0 бит 0)
    bool Displaying() const { return (reg[0x210 / 4] & 1) != 0 && width > 0 && height > 0; }

    // передний буфер -> пиксели XRGB; размер кадра
    void Render(uint32_t* pixels, int& outWidth, int& outHeight) const;

    void Snapshot(PcState& s);

    // счётчики для отладки и теста
    uint64_t triangles = 0;
    uint64_t swaps = 0;
    std::atomic<uint64_t> pixelsOut{ 0 };

    // буферы кадра: 1024 точки на строку, RGB565; Z/W — 16 бит
    static const int Stride = 1024;
    static const int Rows = 1024;


private:

    PcMachine& m;

    uint32_t reg[256] = {};

    // параметры треугольника (в «естественных» единицах): вершины, начало и градиенты R G B Z A S T W
    double ax = 0, ay = 0, bx = 0, by = 0, cx = 0, cy = 0;
    double start[8] = {}, ddx[8] = {}, ddy[8] = {};

    std::vector<uint16_t> color[2];
    std::vector<uint16_t> depth;
    int front = 0;

    int width = 0;
    int height = 0;

    // память текстур (TMU0) и таблицы
    std::vector<uint8_t> tex;
    uint32_t palette[256] = {};

    // ЦАП (ICS5342/ATT20C409): опознание драйвером
    uint8_t dacReg[8] = {};
    uint8_t dacRead = 0;

    void WriteRegister(int index, uint32_t value, int chips);
    void Triangle();

    // всё, что нужно для рисования одного треугольника: снимается при записи команды
    struct TriJob;
    void RasterJob(const TriJob& j, uint32_t ownRows);

    // очередь треугольников в свой поток: процессор гостя не ждёт растеризатор
    struct RasterQueue;
    std::unique_ptr<RasterQueue> queue;
    void Flush() const;

    void FastFill();
    void Swap();
    void UpdateVideo();

    // смещение мип-уровня lod в памяти текстур и размеры нулевого уровня (маски)
    void TextureLayout(uint32_t lodOffset[9], int& wmask, int& hmask) const;

    uint32_t Texel(int s, int t, int lod, const uint32_t lodOffset[9], int wmask, int hmask) const;
    uint32_t Sample(double s, double t, double lod) const;
    uint32_t DecodeTexel(uint32_t raw) const;

    // таблицы декодирования точек: своя на формат, сбрасываются при смене палитры и NCC
    const uint32_t* TexelTable() const;
    void ForgetTexelTables();
    mutable std::vector<uint32_t> luts[64];

    void LfbWrite32(uint32_t offset, uint32_t value);
    uint32_t LfbRead32(uint32_t offset) const;
    void TextureWrite(uint32_t offset, uint32_t value);

    void PixelFromLfb(int x, int y, uint32_t argb, int depthValue, bool writeColor, bool writeDepth);
    int BufferRow(int y, bool flip) const;
    uint16_t* DrawBuffer(int select);
};


// самотест: рисует треугольники через регистры, сохраняет BMP в папку out; 0 — успех
int PcVoodooSelfTest(const char* outFolder);
