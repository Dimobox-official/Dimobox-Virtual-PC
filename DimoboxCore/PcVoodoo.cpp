// 3dfx Voodoo Graphics (SST-1) — см. PcVoodoo.h
#include "PcVoodoo.h"
#include "PcMachine.h"
#include "PcState.h"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <atomic>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <cstring>
#include <cstdio>
#include <utility>
#if defined(__ANDROID__) || defined(__linux__)
#include <sched.h>
#endif
#include <string>


namespace
{
    // регистры FBI (смещение в байтах)
    enum : uint32_t
    {
        RegStatus = 0x000,
        RegVertexAx = 0x008,
        RegStartR = 0x020,
        RegDRdX = 0x040,
        RegDRdY = 0x060,
        RegTriangle = 0x080,
        RegFVertexAx = 0x088,
        RegFStartR = 0x0A0,
        RegFDRdX = 0x0C0,
        RegFDRdY = 0x0E0,
        RegFTriangle = 0x100,
        RegFbzColorPath = 0x104,
        RegFogMode = 0x108,
        RegAlphaMode = 0x10C,
        RegFbzMode = 0x110,
        RegLfbMode = 0x114,
        RegClipLeftRight = 0x118,
        RegClipLowYHighY = 0x11C,
        RegNop = 0x120,
        RegFastFill = 0x124,
        RegSwapBuffer = 0x128,
        RegFogColor = 0x12C,
        RegZaColor = 0x130,
        RegChromaKey = 0x134,
        RegColor0 = 0x144,
        RegColor1 = 0x148,
        RegPixelsIn = 0x14C,
        RegPixelsOut = 0x15C,
        RegFogTable = 0x160,
        RegVideoDimensions = 0x20C,
        RegFbiInit0 = 0x210,
        RegFbiInit1 = 0x214,
        RegFbiInit2 = 0x218,
        RegFbiInit3 = 0x21C,
        RegDacData = 0x22C,
        RegTextureMode = 0x300,
        RegTLod = 0x304,
        RegTexBaseAddr = 0x30C,
        RegTrexInit1 = 0x320,
        RegNccTable0 = 0x324,
        RegNccTable1 = 0x354,
    };

    // параметры: R G B Z A S T W
    enum { PR, PG, PB, PZ, PA, PS, PT, PW };

    // перестановка регистров при fbiInit3 бит 0 и бите 21 адреса (быстрая загрузка треугольника)
    const uint8_t AliasMap[0x40] = {
        0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
        0x08, 0x10, 0x18, 0x09, 0x11, 0x19, 0x0A, 0x12,
        0x1A, 0x0B, 0x13, 0x1B, 0x0C, 0x14, 0x1C, 0x0D,
        0x15, 0x1D, 0x0E, 0x16, 0x1E, 0x0F, 0x17, 0x1F,
        0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27,
        0x28, 0x30, 0x38, 0x29, 0x31, 0x39, 0x2A, 0x32,
        0x3A, 0x2B, 0x33, 0x3B, 0x2C, 0x34, 0x3C, 0x2D,
        0x35, 0x3D, 0x2E, 0x36, 0x3E, 0x2F, 0x37, 0x3F,
    };

    // масштаб «фиксированных» регистров параметров -> естественные единицы
    const double FixedScale[8] = { 1.0 / 4096, 1.0 / 4096, 1.0 / 4096, 1.0 / 4096, 1.0 / 4096,
        1.0 / 262144, 1.0 / 262144, 1.0 / 1073741824.0 };

    double FixedValue(int param, uint32_t v)
    {
        // R G B A — 24 бита со знаком (12.12); Z — 20.12; S T — 14.18; W — 2.30
        int64_t raw = (param == PR || param == PG || param == PB || param == PA) ? (int64_t)((int32_t)(v << 8) >> 8) : (int64_t)(int32_t)v;

        return (double)raw * FixedScale[param];
    }

    float FloatBits(uint32_t v)
    {
        float f;
        std::memcpy(&f, &v, 4);
        return f;
    }

    int Clamp255(int v) { return v < 0 ? 0 : (v > 255 ? 255 : v); }

    uint16_t To565(int r, int g, int b) { return (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3)); }

    uint16_t Dither565(int r, int g, int b, int x, int y)
    {
        // Позиционный дизеринг SST-1: Glide опознаёт TMU по суммам таких точек 4x4.
        static const uint8_t bayer[16] = { 0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5 };
        int d = bayer[(y & 3) * 4 + (x & 3)];
        int r5 = (4 * r + 2 * d + 2) / 33;
        int g6 = (8 * g + 4 * d + 8) / 33;
        int b5 = (4 * b + 2 * d + 2) / 33;

        return (uint16_t)((r5 << 11) | (g6 << 5) | b5);
    }

    void From565(uint16_t p, int& r, int& g, int& b)
    {
        r = ((p >> 11) & 31) * 255 / 31;
        g = ((p >> 5) & 63) * 255 / 63;
        b = (p & 31) * 255 / 31;
    }

    uint16_t From555(uint16_t p)
    {
        return (uint16_t)(((p & 0x7C00) << 1) | ((p & 0x03E0) << 1) | ((p & 0x0200) >> 4) | (p & 0x001F));
    }

    bool Compare(int function, int a, int b)
    {
        switch (function)
        {
        case 0: return false;
        case 1: return a < b;
        case 2: return a == b;
        case 3: return a <= b;
        case 4: return a > b;
        case 5: return a != b;
        case 6: return a >= b;
        default: return true;
        }
    }

    // глубина по W, как у FBI: 4 бита степени и 12 бит мантиссы (больше — дальше)
    int WFloat(double w)
    {
        if (w <= 0)
        {
            return 0xFFFF;
        }

        if (w >= 65536.0)
        {
            return 0;
        }

        uint64_t iterw = (uint64_t)(w * 4294967296.0);

        if (iterw >> 32)
        {
            return 0;
        }

        uint32_t temp = (uint32_t)iterw;

        if (!(temp & 0xFFFF0000u))
        {
            return 0xFFFF;
        }

        int exp = std::countl_zero(temp);
        int v = ((exp << 12) | ((~temp >> (19 - exp)) & 0xFFF)) + 1;

        return v > 0xFFFF ? 0xFFFF : v;
    }

    double SteadyUs()
    {
        using namespace std::chrono;

        return (double)duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count();
    }
}


struct PcVoodoo::TriJob
{
    uint32_t reg[256];
    double ax, ay, bx, by, cx, cy;
    double start[8], ddx[8], ddy[8];
    uint32_t lodOffset[9];
    int wmask, hmask;
    const uint32_t* table;
    uint16_t* buffer;
};


// Поток процессора пишет, несколько потоков читают: каждый рисует одни и те же треугольники, но только свои строки
// экрана. Порядок на строке сохраняется, ждать друг друга на каждом треугольнике не нужно. Свободные потоки спят.
struct PcVoodoo::RasterQueue
{
    static const uint32_t Size = 256;
    static const int MaxWorkers = 4;

    struct alignas(64) Worker
    {
        std::atomic<uint32_t> tail{ 0 };
        std::thread thread;
    };

    std::vector<TriJob> jobs;
    std::atomic<uint32_t> head{ 0 };
    Worker workers[MaxWorkers];
    int count = 0;
    std::atomic<int> sleeping{ 0 };
    std::atomic<bool> quit{ false };
    std::mutex lock;
    std::condition_variable wake;

    RasterQueue() : jobs(Size) {}

    uint32_t Oldest() const
    {
        uint32_t h = head.load(std::memory_order_relaxed);
        uint32_t most = 0;

        for (int i = 0; i < count; i++)
        {
            most = std::max(most, h - workers[i].tail.load(std::memory_order_acquire));
        }

        return h - most;
    }
};


#if defined(__ANDROID__) || defined(__linux__)
// Ядра телефона разные: мощность ядра по его наибольшей частоте (большие ядра ещё и вдвое быстрее на такт; множитель 3 на SD732G хуже: 22 кадра против 26).
// Возвращает номера ядер для потоков и их вес; самое быстрое ядро остаётся процессору гостя.
static std::vector<std::pair<int, int>> RasterCores(int wanted)
{
    std::vector<std::pair<int, int>> cores;     // частота, номер

    for (int i = 0; i < 16; i++)
    {
        char path[96];

        std::snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", i);

        if (FILE* f = std::fopen(path, "r"))
        {
            int khz = 0;

            if (std::fscanf(f, "%d", &khz) == 1)
            {
                cores.push_back({ khz, i });
            }

            std::fclose(f);
        }
    }

    std::vector<std::pair<int, int>> out;

    if (cores.size() < 4)
    {
        return out;
    }

    std::sort(cores.rbegin(), cores.rend());

    if (cores.front().first == cores.back().first)
    {
        return out;     // все ядра одинаковые: привязка не нужна
    }

    const int top = cores.front().first;

    for (size_t i = 1; i < cores.size() && (int)out.size() < wanted; i++)
    {
        const bool big = cores[i].first * 10 >= top * 7;

        out.push_back({ cores[i].second, cores[i].first / 1000 * (big ? 2 : 1) });
    }

    return out;
}
#endif


PcVoodoo::PcVoodoo(PcMachine& machine) : m(machine)
{
    // одно ядро — процессору гостя, остальные можно занять; на 1-3 ядрах переключения съедят выигрыш
    const unsigned hw = std::thread::hardware_concurrency();
    int count = hw >= 8 ? 4 : hw >= 6 ? 3 : hw >= 4 ? 2 : 0;

    if (char* v = nullptr; _dupenv_s(&v, nullptr, "DIMOBOX_VOODOO_THREADS") == 0 && v)
    {
        count = std::clamp(std::atoi(v), 0, (int)RasterQueue::MaxWorkers);
        std::free(v);
    }

    if (count > 0)
    {
        queue = std::make_unique<RasterQueue>();

        RasterQueue* q = queue.get();

        q->count = count;

        // 16 номеров строк (y & 15) делятся между потоками по весам, вперемешку: нагрузка ровнее
        int weights[RasterQueue::MaxWorkers] = { 1, 1, 1, 1 };
        int pin[RasterQueue::MaxWorkers] = { -1, -1, -1, -1 };

#if defined(__ANDROID__) || defined(__linux__)
        {
            std::vector<std::pair<int, int>> cores = RasterCores(count);

            if ((int)cores.size() == count)
            {
                for (int i = 0; i < count; i++)
                {
                    pin[i] = cores[i].first;
                    weights[i] = cores[i].second;
                }
            }
        }
#endif

        uint32_t masks[RasterQueue::MaxWorkers] = {};
        double credit[RasterQueue::MaxWorkers] = {};
        double total = 0;

        for (int i = 0; i < count; i++)
        {
            total += weights[i];
        }

        for (int row = 0; row < 16; row++)
        {
            int best = 0;

            for (int i = 0; i < count; i++)
            {
                credit[i] += weights[i] / total;

                if (credit[i] > credit[best])
                {
                    best = i;
                }
            }

            credit[best] -= 1.0;
            masks[best] |= 1u << row;
        }

        for (int part = 0; part < count; part++)
        {
            const uint32_t ownRows = masks[part];
            const int core = pin[part];

            q->workers[part].thread = std::thread([this, q, part, ownRows, core]
                {
                    std::atomic<uint32_t>& own = q->workers[part].tail;

#if defined(__ANDROID__) || defined(__linux__)
                    if (core >= 0)
                    {
                        cpu_set_t set;

                        CPU_ZERO(&set);
                        CPU_SET(core, &set);
                        sched_setaffinity(0, sizeof(set), &set);
                    }
#else
                    (void)core;
#endif

                    for (;;)
                    {
                        uint32_t tail = own.load(std::memory_order_relaxed);

                        if (tail == q->head.load(std::memory_order_acquire))
                        {
                            // короткое ожидание дешевле сна: в кадре треугольники идут плотно
                            bool got = false;

                            for (int i = 0; i < 2000 && !got; i++)
                            {
                                got = tail != q->head.load(std::memory_order_acquire);
                            }

                            if (!got)
                            {
                                std::unique_lock<std::mutex> guard(q->lock);

                                q->sleeping.fetch_add(1);
                                q->wake.wait(guard, [&] { return q->quit.load() || tail != q->head.load(); });
                                q->sleeping.fetch_sub(1);

                                if (q->quit.load() && tail == q->head.load())
                                {
                                    return;
                                }
                            }
                        }

                        RasterJob(q->jobs[tail % RasterQueue::Size], ownRows);
                        own.store(tail + 1, std::memory_order_release);
                    }
                });
        }
    }
}


PcVoodoo::~PcVoodoo()
{
    if (queue)
    {
        {
            std::lock_guard<std::mutex> guard(queue->lock);
            queue->quit.store(true);
        }

        queue->wake.notify_all();

        for (int i = 0; i < queue->count; i++)
        {
            queue->workers[i].thread.join();
        }
    }
}


// дождаться, пока все поставленные треугольники нарисованы
void PcVoodoo::Flush() const
{
    if (!queue)
    {
        return;
    }

    while (queue->Oldest() != queue->head.load(std::memory_order_relaxed))
    {
        std::this_thread::yield();
    }
}


void PcVoodoo::ForgetTexelTables()
{
    Flush();

    for (std::vector<uint32_t>& t : luts)
    {
        t.clear();
    }
}


void PcVoodoo::Reset()
{
    Flush();
    std::memset(reg, 0, sizeof(reg));
    std::memset(dacReg, 0, sizeof(dacReg));
    std::memset(palette, 0, sizeof(palette));

    color[0].assign((size_t)Stride * Rows, 0);
    color[1].assign((size_t)Stride * Rows, 0);
    depth.assign((size_t)Stride * Rows, 0);
    // 2 МБ у TMU, как у обычной карты 4 МБ (2 кадр + 2 текстуры): с большим объёмом 3dfxgl.dll
    // кладёт мип-уровни через границу 2 МБ, и Glide останавливается с ошибкой
    tex.assign(2u << 20, 0);

    ax = ay = bx = by = cx = cy = 0;

    for (int i = 0; i < 8; i++)
    {
        start[i] = ddx[i] = ddy[i] = 0;
    }

    front = 0;
    width = 0;
    height = 0;
    dacRead = 0;
    triangles = 0;
    pixelsOut.store(0);
}


// ---------------- доступ по шине ----------------

// отладка: DIMOBOX_VOODOOLOG=1 — первые обращения к карте в stdout
static bool VoodooLogOn()
{
    static const bool on = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_VOODOOLOG"); bool b = v != nullptr; std::free(v); return b; }();
    return on;
}

static void VoodooLog(const char* kind, uint32_t offset, uint32_t value)
{
    static int lines = 0;

    // опрос статуса драйвером — десятки тысяч чтений, в журнале только мешает
    // массовые обращения к кадру и текстурам не журналируем (иначе лимит строк съедается за секунды):
    // важны регистры и PCI; статус не журналируем — это опрос драйвера
    if (lines < 300000 && offset < 0x400000 && !(kind[0] == 'R' && offset == 0))
    {
        lines++;
        std::printf("vd %s %06X %08X\n", kind, offset, value);
        std::fflush(stdout);
    }
}


uint32_t PcVoodoo::Read32(uint32_t offset)
{
    if (VoodooLogOn())
    {
        const uint32_t value = ReadInner(offset);

        VoodooLog("R", offset & (BarSize - 1), value);
        return value;
    }

    return ReadInner(offset);
}


uint32_t PcVoodoo::ReadInner(uint32_t offset)
{
    offset &= BarSize - 1;

    if (offset >= 0x400000)
    {
        Flush();                    // линейный кадр: гость должен видеть уже нарисованное
    }

    if (offset >= 0x800000)
    {
        return 0xFFFFFFFF;          // память текстур только на запись
    }

    if (offset >= 0x400000)
    {
        return LfbRead32(offset - 0x400000);
    }

    uint32_t index = (offset >> 2) & 0xFF;

    switch (index * 4)
    {
    case RegStatus:
    {
        // свободно 63 места в FIFO и 0xFFFF в FIFO памяти, ничем не занят; бит 6 — обратный ход луча
        bool retrace = std::fmod(SteadyUs(), 16667.0) < 1000.0;

        return 0x0FFFF03Fu | (retrace ? 0x40u : 0u) | ((uint32_t)(front & 3) << 10);
    }

    case RegFbiInit2:
        // initEnable (PCI 40h) бит 2: чтение fbiInit2 отдаёт ответ ЦАП
        if (m.pci.ReadConfig(0, Devfn, 0x40, 4) & 4)
        {
            return dacRead;
        }

        return reg[index];

    case RegPixelsOut:
    case RegPixelsIn:
        Flush();
        return (uint32_t)pixelsOut & 0xFFFFFF;

    default:
        return reg[index];
    }
}


uint8_t PcVoodoo::Read8(uint32_t offset)
{
    return (uint8_t)(Read32(offset & ~3u) >> (8 * (offset & 3)));
}


void PcVoodoo::Write32(uint32_t offset, uint32_t value)
{
    if (VoodooLogOn())
    {
        VoodooLog("W", offset & (BarSize - 1), value);
    }

    // линейный кадр и текстуры: только после уже поставленных треугольников
    if ((offset & (BarSize - 1)) >= 0x400000)
    {
        Flush();
    }

    offset &= BarSize - 1;

    if (offset >= 0x800000)
    {
        TextureWrite(offset - 0x800000, value);
        return;
    }

    if (offset >= 0x400000)
    {
        LfbWrite32(offset - 0x400000, value);
        return;
    }

    int index = (int)((offset >> 2) & 0xFF);
    int chips = (int)((offset >> 10) & 0xF);

    if ((offset & 0x200000) && (reg[RegFbiInit3 / 4] & 1) && index < 0x40)
    {
        index = AliasMap[index];
    }

    WriteRegister(index, value, chips);
}


void PcVoodoo::Write8(uint32_t offset, uint8_t value)
{
    // линейный кадр и текстуры: только после уже поставленных треугольников
    if ((offset & (BarSize - 1)) >= 0x400000)
    {
        Flush();
    }

    offset &= BarSize - 1;

    // побайтно пишут только в кадр (16-битные форматы): меняем половину точки
    if (offset >= 0x400000 && offset < 0x800000)
    {
        uint32_t off = offset - 0x400000;
        uint32_t lfbMode = reg[RegLfbMode / 4];
        int format = lfbMode & 0xF;

        if (format >= 4 && format != 15)
        {
            return;
        }

        int y = (int)(off >> 11);
        int x = (int)((off & 0x7FF) >> 1);
        int row = BufferRow(y, (lfbMode >> 13) & 1);

        if (row < 0)
        {
            return;
        }

        uint16_t* buffer = format == 15 ? depth.data() : DrawBuffer((lfbMode >> 4) & 3);
        uint16_t& p = buffer[(size_t)row * Stride + x];

        p = (off & 1) ? (uint16_t)((p & 0x00FF) | (value << 8)) : (uint16_t)((p & 0xFF00) | value);
    }
}


// ---------------- регистры ----------------

void PcVoodoo::WriteRegister(int index, uint32_t value, int chips)
{
    uint32_t offset = (uint32_t)index * 4;

    // вершины 12.4
    if (offset >= RegVertexAx && offset < RegStartR)
    {
        double v = (double)(int16_t)(value & 0xFFFF) / 16.0;

        switch (offset)
        {
        case 0x008: ax = v; break;
        case 0x00C: ay = v; break;
        case 0x010: bx = v; break;
        case 0x014: by = v; break;
        case 0x018: cx = v; break;
        default: cy = v; break;
        }

        return;
    }

    // начальные значения и градиенты (фиксированная точка)
    if (offset >= RegStartR && offset < RegTriangle)
    {
        int group = (int)((offset - RegStartR) / 0x20);
        int param = (int)(((offset - RegStartR) & 0x1F) / 4);
        double v = FixedValue(param, value);

        (group == 0 ? start : (group == 1 ? ddx : ddy))[param] = v;
        return;
    }

    if (offset >= RegFVertexAx && offset < RegFStartR)
    {
        // Glide смещает float-координаты на 3<<18: так SST-1 переводит их в целые без округления.
        double v = FloatBits(value) - 786432.0f;

        switch (offset)
        {
        case 0x088: ax = v; break;
        case 0x08C: ay = v; break;
        case 0x090: bx = v; break;
        case 0x094: by = v; break;
        case 0x098: cx = v; break;
        default: cy = v; break;
        }

        return;
    }

    if (offset >= RegFStartR && offset < RegFTriangle)
    {
        int group = (int)((offset - RegFStartR) / 0x20);
        int param = (int)(((offset - RegFStartR) & 0x1F) / 4);

        (group == 0 ? start : (group == 1 ? ddx : ddy))[param] = FloatBits(value);
        return;
    }

    switch (offset)
    {
    case RegTriangle:
    case RegFTriangle:
        reg[index] = value;
        Triangle();
        return;

    case RegNop:
        Flush();
        pixelsOut = 0;
        return;

    case RegFastFill:
        FastFill();
        return;

    case RegSwapBuffer:
        Swap();
        return;

    case RegDacData:
    {
        int regnum = (int)((value >> 8) & 7);

        if (value & 0x800)
        {
            // чтение регистра ЦАП: опознание (как у MAME — «чтобы драйвер был доволен»)
            if (regnum == 5)
            {
                switch (dacReg[7])
                {
                case 0x01: dacRead = 0x55; break;
                case 0x07: dacRead = 0x71; break;
                case 0x0B: dacRead = 0x79; break;
                default: dacRead = 0; break;
                }
            }
            else
            {
                dacRead = dacReg[regnum];
            }
        }
        else
        {
            dacReg[regnum] = (uint8_t)value;
        }

        reg[index] = value;
        return;
    }

    default:
        break;
    }

    // регистры TMU (300h и выше) — только если адрес выбирает TMU0 (или все микросхемы)
    if (offset >= RegTextureMode && chips != 0 && !(chips & 2))
    {
        return;
    }

    // палитра P8: запись в I/Q таблицы NCC 0 с битом 31
    if (offset >= RegNccTable0 + 16 && offset < RegNccTable0 + 48 && (value & 0x80000000u))
    {
        int entry = (int)(((value >> 23) & 0xFE) | (uint32_t)(index & 1));

        palette[entry] = 0xFF000000u | (value & 0xFFFFFF);
        ForgetTexelTables();
        return;
    }

    reg[index] = value;

    if (offset >= RegNccTable0 && offset < RegNccTable1 + 48)
    {
        ForgetTexelTables();
    }

    if (offset == RegVideoDimensions || offset == RegFbiInit0 || offset == RegFbiInit1)
    {
        UpdateVideo();
    }
}


void PcVoodoo::UpdateVideo()
{
    uint32_t v = reg[RegVideoDimensions / 4];
    int w = (int)(v & 0xFFF) + 1;
    int h = (int)((v >> 16) & 0xFFF);

    width = (w > 1 && w <= Stride) ? w : 0;
    height = (h > 0 && h <= Rows) ? h : 0;
}


int PcVoodoo::BufferRow(int y, bool flip) const
{
    if (flip)
    {
        y = (int)((reg[RegFbiInit3 / 4] >> 22) & 0x3FF) - y;
    }

    return (y >= 0 && y < Rows) ? y : -1;
}


uint16_t* PcVoodoo::DrawBuffer(int select)
{
    // 0 — передний, 1 — задний
    return color[select == 0 ? front : 1 - front].data();
}


void PcVoodoo::Swap()
{
    Flush();
    front ^= 1;
    swaps++;
}


void PcVoodoo::FastFill()
{
    Flush();

    uint32_t fbz = reg[RegFbzMode / 4];
    int left = (int)((reg[RegClipLeftRight / 4] >> 16) & 0x3FF);
    int right = (int)(reg[RegClipLeftRight / 4] & 0x3FF);
    int top = (int)((reg[RegClipLowYHighY / 4] >> 16) & 0x3FF);
    int bottom = (int)(reg[RegClipLowYHighY / 4] & 0x3FF);
    uint32_t c1 = reg[RegColor1 / 4];
    uint16_t pixel = To565((c1 >> 16) & 0xFF, (c1 >> 8) & 0xFF, c1 & 0xFF);
    uint16_t z = (uint16_t)(reg[RegZaColor / 4] & 0xFFFF);
    uint16_t* buffer = DrawBuffer((fbz >> 14) & 3);
    bool flip = (fbz >> 17) & 1;

    for (int y = top; y < bottom; y++)
    {
        int row = BufferRow(y, flip);

        if (row < 0)
        {
            continue;
        }

        const int end = std::min(right, Stride);

        if (left < end)
        {
            if (fbz & 0x200) std::fill(buffer + (size_t)row * Stride + left, buffer + (size_t)row * Stride + end, pixel);
            if (fbz & 0x400) std::fill(depth.data() + (size_t)row * Stride + left, depth.data() + (size_t)row * Stride + end, z);
        }
    }
}


// ---------------- текстуры ----------------

void PcVoodoo::TextureLayout(uint32_t lodOffset[9], int& wmask, int& hmask) const
{
    uint32_t tlod = reg[RegTLod / 4];
    int aspect = (int)((tlod >> 21) & 3);
    bool sWider = (tlod >> 23) & 1;
    int format = (int)((reg[RegTextureMode / 4] >> 8) & 0xF);
    int bppShift = format >= 8 ? 1 : 0;

    wmask = 0xFF;
    hmask = 0xFF;

    if (sWider) hmask >>= aspect; else wmask >>= aspect;

    // texBaseAddr — адрес уровня 0 (256 точек), даже если его нет; уровни лежат подряд
    uint32_t base = (reg[RegTexBaseAddr / 4] & 0x7FFFF) << 3;

    lodOffset[0] = base;

    for (int lod = 1; lod <= 8; lod++)
    {
        uint32_t size = (uint32_t)(((wmask >> (lod - 1)) + 1) * ((hmask >> (lod - 1)) + 1));

        if (lod >= 4 && size < 4)
        {
            size = 4;
        }

        base += size << bppShift;
        lodOffset[lod] = base;
    }
}


uint32_t PcVoodoo::DecodeTexel(uint32_t raw) const
{
    uint32_t mode = reg[RegTextureMode / 4];
    int format = (int)((mode >> 8) & 0xF);

    auto argb = [](int a, int r, int g, int b) { return ((uint32_t)a << 24) | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b; };

    auto rgb332 = [&](uint32_t v, int a) { return argb(a, ((v >> 5) & 7) * 255 / 7, ((v >> 2) & 7) * 255 / 7, (v & 3) * 85); };

    auto ncc = [&](uint32_t v, int a)
    {
        uint32_t base = ((mode >> 5) & 1) ? RegNccTable1 / 4 : RegNccTable0 / 4;
        int yv = (int)((reg[base + ((v >> 4) & 15) / 4] >> (8 * (((v >> 4) & 15) % 4))) & 0xFF);
        uint32_t iv = reg[base + 4 + ((v >> 2) & 3)];
        uint32_t qv = reg[base + 8 + (v & 3)];
        auto s9 = [](uint32_t x) { return (int)((int32_t)(x << 23) >> 23); };
        int r = yv + s9(iv >> 18) + s9(qv >> 18);
        int g = yv + s9(iv >> 9) + s9(qv >> 9);
        int b = yv + s9(iv) + s9(qv);

        return argb(a, Clamp255(r), Clamp255(g), Clamp255(b));
    };

    switch (format)
    {
    case 0: return rgb332(raw, 255);
    case 1: return ncc(raw, 255);
    case 2: return argb((int)raw, (int)raw, (int)raw, (int)raw);
    case 3: return argb(255, (int)raw, (int)raw, (int)raw);
    case 4: { int i = (int)(raw & 15) * 17; return argb((int)((raw >> 4) & 15) * 17, i, i, i); }
    case 5: case 6: return 0xFF000000u | (palette[raw & 0xFF] & 0xFFFFFF);
    case 8: return rgb332(raw & 0xFF, (int)(raw >> 8));
    case 9: return ncc(raw & 0xFF, (int)(raw >> 8));
    case 10: { int r, g, b; From565((uint16_t)raw, r, g, b); return argb(255, r, g, b); }
    case 11: { int r, g, b; From565(From555((uint16_t)raw), r, g, b); return argb((raw & 0x8000) ? 255 : 0, r, g, b); }
    case 12: return argb((int)((raw >> 12) & 15) * 17, (int)((raw >> 8) & 15) * 17, (int)((raw >> 4) & 15) * 17, (int)(raw & 15) * 17);
    case 13: return argb((int)(raw >> 8), (int)(raw & 0xFF), (int)(raw & 0xFF), (int)(raw & 0xFF));
    case 14: return ((raw >> 8) << 24) | (palette[raw & 0xFF] & 0xFFFFFF);
    default: return 0xFFFFFFFFu;
    }
}


uint32_t PcVoodoo::Texel(int s, int t, int lod, const uint32_t lodOffset[9], int wmask, int hmask) const
{
    uint32_t mode = reg[RegTextureMode / 4];
    int smask = wmask >> lod;
    int tmask = hmask >> lod;

    if (mode & 0x40) s = std::clamp(s, 0, smask); else s &= smask;
    if (mode & 0x80) t = std::clamp(t, 0, tmask); else t &= tmask;

    int format = (int)((mode >> 8) & 0xF);
    uint32_t mask = (uint32_t)tex.size() - 1;
    uint32_t raw;

    if (format >= 8)
    {
        uint32_t a = lodOffset[lod] + ((uint32_t)t * (uint32_t)(smask + 1) + (uint32_t)s) * 2;
        raw = (uint32_t)tex[a & mask] | ((uint32_t)tex[(a + 1) & mask] << 8);
    }
    else
    {
        uint32_t a = lodOffset[lod] + (uint32_t)t * (uint32_t)(smask + 1) + (uint32_t)s;
        raw = tex[a & mask];
    }

    return DecodeTexel(raw);
}


uint32_t PcVoodoo::Sample(double s, double t, double lod) const
{
    uint32_t tlod = reg[RegTLod / 4];
    uint32_t mode = reg[RegTextureMode / 4];
    double lodMin = (double)(tlod & 0x3F) / 4.0;
    double lodMax = (double)((tlod >> 6) & 0x3F) / 4.0;

    lod = std::clamp(lod, lodMin, std::min(lodMax, 8.0));

    int ilod = std::clamp((int)lod, 0, 8);
    uint32_t lodOffset[9];
    int wmask, hmask;

    TextureLayout(lodOffset, wmask, hmask);

    double scale = 1.0 / (double)(1 << ilod);
    double ss = s * scale;
    double tt = t * scale;

    // билинейная фильтрация: для уменьшения — бит 1, для увеличения — бит 2
    bool bilinear = lod > lodMin + 0.001 ? (mode & 0x02) != 0 : (mode & 0x04) != 0;

    if (!bilinear)
    {
        return Texel((int)std::floor(ss), (int)std::floor(tt), ilod, lodOffset, wmask, hmask);
    }

    ss -= 0.5;
    tt -= 0.5;

    int s0 = (int)std::floor(ss), t0 = (int)std::floor(tt);
    double fs = ss - s0, ft = tt - t0;

    uint32_t c00 = Texel(s0, t0, ilod, lodOffset, wmask, hmask);
    uint32_t c10 = Texel(s0 + 1, t0, ilod, lodOffset, wmask, hmask);
    uint32_t c01 = Texel(s0, t0 + 1, ilod, lodOffset, wmask, hmask);
    uint32_t c11 = Texel(s0 + 1, t0 + 1, ilod, lodOffset, wmask, hmask);

    uint32_t out = 0;

    for (int shift = 0; shift < 32; shift += 8)
    {
        double a = (double)((c00 >> shift) & 0xFF) * (1 - fs) + (double)((c10 >> shift) & 0xFF) * fs;
        double b = (double)((c01 >> shift) & 0xFF) * (1 - fs) + (double)((c11 >> shift) & 0xFF) * fs;
        int v = (int)(a * (1 - ft) + b * ft + 0.5);

        out |= (uint32_t)Clamp255(v) << shift;
    }

    return out;
}


void PcVoodoo::TextureWrite(uint32_t offset, uint32_t value)
{
    uint32_t mode = reg[RegTextureMode / 4];
    int format = (int)((mode >> 8) & 0xF);
    uint32_t dw = offset >> 2;
    int lod = (int)((dw >> 15) & 0xF);
    uint32_t tt = (dw >> 7) & 0xFF;

    if (lod > 8)
    {
        return;
    }

    uint32_t lodOffset[9];
    int wmask, hmask;

    TextureLayout(lodOffset, wmask, hmask);

    uint32_t rowTexels = (uint32_t)(wmask >> lod) + 1;
    uint32_t mask = (uint32_t)tex.size() - 1;

    if (format < 8)
    {
        if (mode & 0x80000000u)
        {
            // последовательная загрузка 8 бит: 4 точки в слове
            uint32_t ts = (dw << 2) & 0xFC;
            uint32_t a = lodOffset[lod] + tt * rowTexels + ts;

            for (int i = 0; i < 4; i++)
            {
                tex[(a + (uint32_t)i) & mask] = (uint8_t)(value >> (8 * i));
            }
        }
        else
        {
            uint32_t ts = (dw << 1) & 0xFC;
            uint32_t a = lodOffset[lod] + tt * rowTexels + ts;

            tex[a & mask] = (uint8_t)value;
            tex[(a + 1) & mask] = (uint8_t)(value >> 16);
        }

        return;
    }

    uint32_t ts = (dw << 1) & 0xFE;
    uint32_t a = lodOffset[lod] + (tt * rowTexels + ts) * 2;

    for (int i = 0; i < 4; i++)
    {
        tex[(a + (uint32_t)i) & mask] = (uint8_t)(value >> (8 * i));
    }
}


// ---------------- линейный кадр ----------------

void PcVoodoo::PixelFromLfb(int x, int y, uint32_t argb, int depthValue, bool writeColor, bool writeDepth)
{
    uint32_t lfbMode = reg[RegLfbMode / 4];
    int row = BufferRow(y, (lfbMode >> 13) & 1);

    if (row < 0 || x < 0 || x >= Stride)
    {
        return;
    }

    size_t at = (size_t)row * Stride + x;

    if (writeColor)
    {
        DrawBuffer((lfbMode >> 4) & 3)[at] = To565((argb >> 16) & 0xFF, (argb >> 8) & 0xFF, argb & 0xFF);
    }

    if (writeDepth)
    {
        depth[at] = (uint16_t)depthValue;
    }
}


void PcVoodoo::LfbWrite32(uint32_t off, uint32_t value)
{
    uint32_t lfbMode = reg[RegLfbMode / 4];
    int format = (int)(lfbMode & 0xF);

    if (lfbMode & 0x800) value = (value >> 16) | (value << 16);
    if (lfbMode & 0x1000) value = ((value & 0xFF) << 24) | ((value & 0xFF00) << 8) | ((value >> 8) & 0xFF00) | (value >> 24);

    auto expand = [&](uint16_t p, int fmt) -> uint32_t
    {
        if (fmt == 1 || fmt == 2) p = From555(p);

        int r, g, b;
        From565(p, r, g, b);

        return ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
    };

    if (format < 4 || format == 15)
    {
        int y = (int)(off >> 11);
        int x = (int)((off & 0x7FF) >> 1) & ~1;

        for (int i = 0; i < 2; i++)
        {
            uint16_t p = (uint16_t)(value >> (16 * i));

            if (format == 15) PixelFromLfb(x + i, y, 0, p, false, true);
            else PixelFromLfb(x + i, y, expand(p, format), 0, true, false);
        }

        return;
    }

    int y = (int)(off >> 12);
    int x = (int)((off & 0xFFF) >> 2);

    if (format == 4 || format == 5)
    {
        uint32_t c = value;

        // порядок каналов (биты 10..9): ARGB, ABGR, RGBA, BGRA
        switch ((lfbMode >> 9) & 3)
        {
        case 1: c = (c & 0xFF00FF00u) | ((c >> 16) & 0xFF) | ((c & 0xFF) << 16); break;
        case 2: c = c >> 8; break;
        case 3: c = ((c >> 8) & 0xFF) << 16 | ((c >> 16) & 0xFF) << 8 | (c >> 24); break;
        default: break;
        }

        PixelFromLfb(x, y, c, 0, true, false);
        return;
    }

    if (format >= 12 && format <= 14)
    {
        PixelFromLfb(x, y, expand((uint16_t)value, format - 12), (int)(value >> 16), true, true);
    }
}


uint32_t PcVoodoo::LfbRead32(uint32_t off) const
{
    uint32_t lfbMode = reg[RegLfbMode / 4];
    int select = (int)((lfbMode >> 6) & 3);
    int y = (int)(off >> 11);
    int x = (int)((off & 0x7FF) >> 1) & ~1;
    int row = BufferRow(y, (lfbMode >> 13) & 1);

    if (row < 0)
    {
        return 0xFFFFFFFF;
    }

    const uint16_t* buffer = select == 2 ? depth.data() : color[select == 0 ? front : 1 - front].data();
    size_t at = (size_t)row * Stride + (size_t)x;
    uint32_t v = (uint32_t)buffer[at] | ((uint32_t)buffer[at + 1] << 16);

    if (lfbMode & 0x8000) v = (v >> 16) | (v << 16);

    return v;
}


// ---------------- треугольник ----------------

namespace
{

    // пул потоков растеризатора: большой треугольник делится по строкам (строка y — потоку y % n)
    class RasterPool
    {

    public:

        static RasterPool& Get()
        {
            static RasterPool pool;
            return pool;
        }

        int Threads() const { return (int)workers.size() + 1; }

        // job(часть, всего частей) во всех потоках, включая вызывающий; возврат — когда все закончили
        void Run(const std::function<void(int, int)>& job)
        {
            if (workers.empty())
            {
                job(0, 1);
                return;
            }

            {
                std::lock_guard<std::mutex> guard(lock);
                current = &job;
                remaining = (int)workers.size();
                generation++;
            }

            wake.notify_all();
            job(0, Threads());

            std::unique_lock<std::mutex> guard(lock);
            done.wait(guard, [&] { return remaining == 0; });
            current = nullptr;
        }

        ~RasterPool()
        {
            {
                std::lock_guard<std::mutex> guard(lock);
                quit = true;
                generation++;
            }

            wake.notify_all();

            for (std::thread& t : workers)
            {
                t.join();
            }
        }


    private:

        RasterPool()
        {
            // эмулятору нужен свой поток процессора; растеризатору — до 3 помощников
            unsigned hw = std::thread::hardware_concurrency();
            int helpers = hw >= 4 ? (int)std::min(3u, hw - 2) : 0;

            for (int i = 0; i < helpers; i++)
            {
                workers.emplace_back([this, i] { Loop(i + 1); });
            }
        }

        void Loop(int part)
        {
            uint64_t seen = 0;

            for (;;)
            {
                const std::function<void(int, int)>* job;
                int parts;

                {
                    std::unique_lock<std::mutex> guard(lock);
                    wake.wait(guard, [&] { return generation != seen; });
                    seen = generation;

                    if (quit)
                    {
                        return;
                    }

                    job = current;
                    parts = (int)workers.size() + 1;
                }

                if (job)
                {
                    (*job)(part, parts);
                }

                {
                    std::lock_guard<std::mutex> guard(lock);
                    remaining--;
                }

                done.notify_one();
            }
        }

        std::vector<std::thread> workers;
        std::mutex lock;
        std::condition_variable wake, done;
        const std::function<void(int, int)>* current = nullptr;
        uint64_t generation = 0;
        int remaining = 0;
        bool quit = false;
    };
    // log2 по битам float (точности хватает для выбора мип-уровня)
    inline float FastLog2(float x)
    {
        uint32_t bits;
        std::memcpy(&bits, &x, 4);

        return (float)bits * (1.0f / 8388608.0f) - 127.0f + 0.043f;
    }

    // floor без вызова библиотеки: в цикле точек он заметен
    inline int FastFloor(float x)
    {
        int i = (int)x;

        return i - (x < (float)i ? 1 : 0);
    }

    // линейная смесь двух ARGB с весом f (0..256) — два канала за раз
    inline uint32_t Lerp(uint32_t a, uint32_t b, uint32_t f)
    {
        uint32_t g = 256 - f;
        uint32_t rb = (((a & 0x00FF00FFu) * g + (b & 0x00FF00FFu) * f) >> 8) & 0x00FF00FFu;
        uint32_t ag = (((a >> 8) & 0x00FF00FFu) * g + ((b >> 8) & 0x00FF00FFu) * f) & 0xFF00FF00u;

        return rb | ag;
    }
}


// таблица «сырое значение точки -> ARGB» для текущего формата (и таблиц NCC/палитры)
const uint32_t* PcVoodoo::TexelTable() const
{
    uint32_t mode = reg[RegTextureMode / 4];
    std::vector<uint32_t>& lut = luts[((mode >> 8) & 0xF) | (mode & 0x20)];

    if (lut.empty())
    {
        int format = (int)((mode >> 8) & 0xF);
        int count = format >= 8 ? 65536 : 256;

        lut.resize((size_t)count);

        for (int i = 0; i < count; i++)
        {
            lut[(size_t)i] = DecodeTexel((uint32_t)i);
        }
    }

    return lut.data();
}


void PcVoodoo::Triangle()
{
    triangles++;

    RasterQueue* q = queue.get();
    uint32_t head = 0;
    TriJob local;
    TriJob* job = &local;

    if (q)
    {
        head = q->head.load(std::memory_order_relaxed);

        // очередь полна: подождать растеризатор
        while (head - q->Oldest() >= RasterQueue::Size)
        {
            std::this_thread::yield();
        }

        job = &q->jobs[head % RasterQueue::Size];
    }

    std::memcpy(job->reg, reg, sizeof(reg));
    job->ax = ax; job->ay = ay; job->bx = bx; job->by = by; job->cx = cx; job->cy = cy;
    std::memcpy(job->start, start, sizeof(start));
    std::memcpy(job->ddx, ddx, sizeof(ddx));
    std::memcpy(job->ddy, ddy, sizeof(ddy));
    job->buffer = DrawBuffer((reg[RegFbzMode / 4] >> 14) & 3);
    job->table = nullptr;
    job->wmask = 0;
    job->hmask = 0;

    if ((reg[RegFbzColorPath / 4] >> 27) & 1)
    {
        TextureLayout(job->lodOffset, job->wmask, job->hmask);
        job->table = TexelTable();
    }

    if (!q)
    {
        RasterJob(local, 0);
        return;
    }

    // порядок seq_cst: иначе поток, засыпающий в этот момент, и запись могут разминуться и он не проснётся
    q->head.store(head + 1);

    if (q->sleeping.load() != 0)
    {
        std::lock_guard<std::mutex> guard(q->lock);
        q->wake.notify_all();      // спать могут несколько потоков, работа есть для всех
    }
}


// ownRows == 0: весь треугольник (потоков очереди нет); иначе — только строки с этими номерами (y & 15)
void PcVoodoo::RasterJob(const TriJob& j, uint32_t ownRows)
{
    // те же имена, что у карты, но из снимка: запись регистров гостем не мешает
    const uint32_t* const reg = j.reg;
    const double ax = j.ax, ay = j.ay, bx = j.bx, by = j.by, cx = j.cx, cy = j.cy;
    const double* const start = j.start;
    const double* const ddx = j.ddx;
    const double* const ddy = j.ddy;

    auto BufferRow = [reg](int y, bool flipped)
    {
        if (flipped)
        {
            y = (int)((reg[RegFbiInit3 / 4] >> 22) & 0x3FF) - y;
        }

        return (y >= 0 && y < Rows) ? y : -1;
    };

    const uint32_t fbz = reg[RegFbzMode / 4];
    const uint32_t cp = reg[RegFbzColorPath / 4];
    const uint32_t am = reg[RegAlphaMode / 4];
    const uint32_t fog = reg[RegFogMode / 4];
    const uint32_t tm = reg[RegTextureMode / 4];
    const uint32_t tlod = reg[RegTLod / 4];

    struct V { double x, y; } v[3] = { { ax, ay }, { bx, by }, { cx, cy } };

    std::sort(v, v + 3, [](const V& a, const V& b) { return a.y < b.y; });

    int clipLeft = 0, clipRight = Stride, clipTop = 0, clipBottom = Rows;

    if (fbz & 1)
    {
        clipLeft = (int)((reg[RegClipLeftRight / 4] >> 16) & 0x3FF);
        clipRight = std::min((int)(reg[RegClipLeftRight / 4] & 0x3FF), Stride);
        clipTop = (int)((reg[RegClipLowYHighY / 4] >> 16) & 0x3FF);
        clipBottom = std::min((int)(reg[RegClipLowYHighY / 4] & 0x3FF), Rows);
    }

    const int yStart = std::max((int)std::ceil(v[0].y - 0.5), clipTop);
    const int yEnd = std::min((int)std::ceil(v[2].y - 0.5), clipBottom);

    if (yStart >= yEnd)
    {
        return;
    }

    uint16_t* buffer = j.buffer;
    const bool flip = (fbz >> 17) & 1;
    const bool texturing = (cp >> 27) & 1;
    const bool tmuConfig = (reg[RegTrexInit1 / 4] & (1u << 18)) != 0;

    const uint32_t c0 = reg[RegColor0 / 4];
    const uint32_t c1 = reg[RegColor1 / 4];
    const uint32_t chroma = reg[RegChromaKey / 4] & 0xFFFFFF;
    const uint32_t fogColor = reg[RegFogColor / 4];
    const int zaDepth = (int)(reg[RegZaColor / 4] & 0xFFFF);
    const int alphaRef = (int)(am >> 24);

    // ---- всё, что зависит от режимов, — один раз на треугольник ----
    const bool depthTest = (fbz & 0x10) != 0;
    const int depthFunc = (int)((fbz >> 5) & 7);
    const bool wBuffer = (fbz & 0x08) != 0;
    const bool depthBias = (fbz & 0x10000) != 0;
    const bool depthSource = (fbz & 0x100000) != 0;
    const bool chromaOn = (fbz & 0x02) != 0;
    const bool writeColor = (fbz & 0x200) != 0;
    const bool writeDepth = (fbz & 0x400) != 0;
    const bool alphaTest = (am & 1) != 0;
    const int alphaFunc = (int)((am >> 1) & 7);
    const bool blending = (am & 0x10) != 0;
    const bool fogOn = (fog & 1) != 0;

    // текстура
    uint32_t lodOffset[9] = {};
    int wmask = 0, hmask = 0;
    const uint32_t* table = nullptr;
    const bool perspective = (tm & 1) != 0;
    const bool wide = ((tm >> 8) & 0xF) >= 8;
    const bool clampS = (tm & 0x40) != 0, clampT = (tm & 0x80) != 0;
    const float lodMin = (float)(tlod & 0x3F) / 4.0f;
    const float lodMax = std::min((float)((tlod >> 6) & 0x3F) / 4.0f, 8.0f);
    const float lodBias = (float)((int32_t)(tlod << 14) >> 26) / 4.0f;
    const bool mipmapped = lodMax > lodMin + 0.01f;
    const uint32_t texMask = (uint32_t)tex.size() - 1;

    // частые 16-битные форматы — без таблицы: 256 КБ не помещаются в кэш телефона
    const int texFormat = (int)((tm >> 8) & 0xF);
    const int directFormat = texFormat == 10 ? 1 : texFormat == 11 ? 2 : texFormat == 12 ? 3 : 0;

    if (texturing)
    {
        std::memcpy(lodOffset, j.lodOffset, sizeof(lodOffset));
        wmask = j.wmask;
        hmask = j.hmask;
        table = j.table;
    }

    // сложение в TMU (textureMode): «другой» = 0, «свой» = точка
    const bool tZero = (tm >> 12) & 1, tSub = (tm >> 13) & 1, tRev = (tm >> 17) & 1, tInv = (tm >> 20) & 1;
    const int tSel = (int)((tm >> 14) & 7), tAdd = (int)((tm >> 18) & 3);
    const bool taZero = (tm >> 21) & 1, taSub = (tm >> 22) & 1, taRev = (tm >> 26) & 1, taInv = (tm >> 29) & 1;
    const int taSel = (int)((tm >> 23) & 7), taAdd = (int)((tm >> 27) & 3);
    // частый случай: точка проходит как есть (GR_COMBINE_FUNCTION_LOCAL)
    const bool texPass = tZero && !tSub && tSel == 0 && !tRev && tAdd == 1 && !tInv && taZero && !taSub && taSel == 0 && !taRev && taAdd != 0 && !taInv;
    (void)tZero; (void)taZero;

    // сложение цветов (fbzColorPath)
    const int rgbSel = (int)(cp & 3), aSel = (int)((cp >> 2) & 3);
    const bool localOverride = (cp & 0x80) != 0, localColor0 = ((cp >> 4) & 1) != 0;
    const int aLocalSel = (int)((cp >> 5) & 3);
    const int ms = (int)((cp >> 10) & 7), add = (int)((cp >> 14) & 3);
    const bool zo = (cp >> 8) & 1, sl = (cp >> 9) & 1, rv = (cp >> 13) & 1, inv = (cp >> 16) & 1;
    const int msa = (int)((cp >> 19) & 7), adda = (int)((cp >> 23) & 3);
    const bool zoa = (cp >> 17) & 1, sla = (cp >> 18) & 1, rva = (cp >> 22) & 1, inva = (cp >> 25) & 1;
    // частый случай: результат = «другой» цвет без изменений
    const bool ccPass = !zo && !sl && ms == 0 && !rv && add == 0 && !inv;
    const bool caPass = !zoa && !sla && msa == 0 && !rva && adda == 0 && !inva;

    const int sf = (int)((am >> 8) & 15), df = (int)((am >> 12) & 15);

    auto combine = [](int other, int local, int factor, bool zeroOther, bool subLocal, bool reverse, int addValue, bool invert)
    {
        int value = zeroOther ? 0 : other;

        if (subLocal) value -= local;
        if (!reverse) factor ^= 0xFF;

        value = (value * (factor + 1)) >> 8;
        value += addValue;
        value = Clamp255(value);

        return invert ? 255 - value : value;
    };

    auto tcombine = [](int local, int alphaLocal, int sel, bool subLocal, bool reverse, int addMode, bool invert)
    {
        int value = subLocal ? -local : 0;
        int factor = sel == 1 ? local : (sel == 3 ? alphaLocal : 0);

        if (!reverse) factor ^= 0xFF;

        value = (value * (factor + 1)) >> 8;

        if (addMode == 1) value += local;
        else if (addMode == 2) value += alphaLocal;

        value = Clamp255(value);

        return invert ? 255 - value : value;
    };

    // наклоны рёбер — один раз на треугольник
    const double slopeLong = v[2].y == v[0].y ? 0.0 : (v[2].x - v[0].x) / (v[2].y - v[0].y);
    const double slopeTop = v[1].y == v[0].y ? 0.0 : (v[1].x - v[0].x) / (v[1].y - v[0].y);
    const double slopeBottom = v[2].y == v[1].y ? 0.0 : (v[2].x - v[1].x) / (v[2].y - v[1].y);
    const uint8_t* const texData = tex.data();

    // множители смешивания без зависимости от канала — один раз на точку, а не три
    const bool srcPerChannel = sf == 2 || sf == 6;
    const bool dstPerChannel = df == 2 || df == 6 || df == 15;

    std::atomic<uint64_t> drawn{ 0 };

    auto rows = [&](int part, int parts)
    {
    uint64_t count = 0;

    for (int y = yStart + part; y < yEnd; y += parts)
    {
        // строка принадлежит потоку по её номеру на экране: так порядок треугольников на строке сохраняется
        if (ownRows && !((ownRows >> (y & 15)) & 1))
        {
            continue;
        }

        double yc = y + 0.5;
        double xl = v[0].x + slopeLong * (yc - v[0].y);
        double xr = yc < v[1].y ? v[0].x + slopeTop * (yc - v[0].y) : v[1].x + slopeBottom * (yc - v[1].y);

        if (xl > xr)
        {
            std::swap(xl, xr);
        }

        int x0 = std::max((int)std::ceil(xl - 0.5), clipLeft);
        int x1 = std::min((int)std::ceil(xr - 0.5), clipRight);
        int row = BufferRow(y, flip);

        if (row < 0 || x0 >= x1)
        {
            continue;
        }

        // параметры в первой точке строки; дальше — шаг по X
        double p[8];

        for (int i = 0; i < 8; i++)
        {
            p[i] = start[i] + ((x0 + 0.5) - ax) * ddx[i] + (yc - ay) * ddy[i];
        }

        uint16_t* line = buffer + (size_t)row * Stride;
        uint16_t* zline = depth.data() + (size_t)row * Stride;

        int spanStart = x0, spanEnd = x0;
        float spanS = 0, spanT = 0, spanStepS = 0, spanStepT = 0, scale = 1.0f;
        int smask = 0, tmask = 0, rowTexels = 1, lastS = INT32_MIN, lastT = 0;
        uint32_t base = 0, t00 = 0, t10 = 0, t01 = 0, t11 = 0;
        bool bilinear = false;

        for (int x = x0; x < x1; x++, p[0] += ddx[0], p[1] += ddx[1], p[2] += ddx[2], p[3] += ddx[3], p[4] += ddx[4], p[5] += ddx[5], p[6] += ddx[6], p[7] += ddx[7])
        {
            int z = p[PZ] <= 0 ? 0 : (p[PZ] >= 65535.0 ? 0xFFFF : (int)p[PZ]);

            // глубина
            int depthValue = wBuffer ? WFloat(p[PW]) : z;

            if (depthBias)
            {
                depthValue = std::clamp(depthValue + (int)(int16_t)zaDepth, 0, 0xFFFF);
            }

            if (depthTest && !Compare(depthFunc, depthSource ? zaDepth : depthValue, zline[x]))
            {
                continue;
            }

            int ir = Clamp255((int)p[PR]);
            int ig = Clamp255((int)p[PG]);
            int ib = Clamp255((int)p[PB]);
            int ia = Clamp255((int)p[PA]);

            // текстура
            int tr = 255, tg = 255, tb = 255, ta = 255;

            if (texturing)
            {
                // отрезок до 8 точек: деление на W и мип-уровень — на его концах, внутри линейно
                if (x >= spanEnd)
                {
                    spanStart = x;
                    spanEnd = std::min(x + 8, x1);

                    float sA = (float)p[PS], tA = (float)p[PT];
                    float oneOverW = 1.0f;

                    if (perspective)
                    {
                        const int steps = spanEnd - x;
                        const float wA = (float)p[PW];
                        const float wB = (float)(p[PW] + steps * ddx[PW]);
                        const float invB = std::fabs(wB) < 1e-12f ? 1e12f : 1.0f / wB;
                        const float sB = (float)(p[PS] + steps * ddx[PS]) * invB;
                        const float tB = (float)(p[PT] + steps * ddx[PT]) * invB;

                        oneOverW = std::fabs(wA) < 1e-12f ? 1e12f : 1.0f / wA;
                        sA *= oneOverW;
                        tA *= oneOverW;
                        spanS = sA;
                        spanT = tA;
                        spanStepS = (sB - sA) / (float)steps;
                        spanStepT = (tB - tA) / (float)steps;
                    }
                    else
                    {
                        spanS = sA;
                        spanT = tA;
                        spanStepS = (float)ddx[PS];
                        spanStepT = (float)ddx[PT];
                    }

                    float lod = lodMin;

                    if (mipmapped)
                    {
                        float dsx = (float)ddx[PS], dtx = (float)ddx[PT], dsy = (float)ddy[PS], dty = (float)ddy[PT];

                        if (perspective)
                        {
                            dsx = (dsx - sA * (float)ddx[PW]) * oneOverW;
                            dtx = (dtx - tA * (float)ddx[PW]) * oneOverW;
                            dsy = (dsy - sA * (float)ddy[PW]) * oneOverW;
                            dty = (dty - tA * (float)ddy[PW]) * oneOverW;
                        }

                        float rho = std::max(std::max(std::fabs(dsx), std::fabs(dtx)), std::max(std::fabs(dsy), std::fabs(dty)));

                        lod = std::clamp((rho > 1e-9f ? FastLog2(rho) : -8.0f) + lodBias, lodMin, lodMax);
                    }

                    const int ilod = (int)lod;

                    smask = wmask >> ilod;
                    tmask = hmask >> ilod;
                    rowTexels = smask + 1;
                    base = lodOffset[ilod];
                    scale = 1.0f / (float)(1 << ilod);
                    bilinear = lod > lodMin + 0.001f ? (tm & 0x02) != 0 : (tm & 0x04) != 0;
                    lastS = INT32_MIN;
                }

                const float s = spanS + spanStepS * (float)(x - spanStart);
                const float t = spanT + spanStepT * (float)(x - spanStart);

                auto fetch = [&](int ss, int tt) -> uint32_t
                {
                    ss = clampS ? std::clamp(ss, 0, smask) : (ss & smask);
                    tt = clampT ? std::clamp(tt, 0, tmask) : (tt & tmask);

                    if (wide)
                    {
                        uint32_t a = (base + ((uint32_t)tt * (uint32_t)rowTexels + (uint32_t)ss) * 2) & texMask;

                        const uint32_t raw = (uint32_t)texData[a] | ((uint32_t)texData[(a + 1) & texMask] << 8);

                        switch (directFormat)
                        {
                        case 1: { int cr, cg, cb; From565((uint16_t)raw, cr, cg, cb); return 0xFF000000u | ((uint32_t)cr << 16) | ((uint32_t)cg << 8) | (uint32_t)cb; }
                        case 2: { int cr, cg, cb; From565(From555((uint16_t)raw), cr, cg, cb); return ((raw & 0x8000) ? 0xFF000000u : 0u) | ((uint32_t)cr << 16) | ((uint32_t)cg << 8) | (uint32_t)cb; }
                        case 3: return (((raw >> 12) & 15) * 17u << 24) | (((raw >> 8) & 15) * 17u << 16) | (((raw >> 4) & 15) * 17u << 8) | ((raw & 15) * 17u);
                        default: return table[raw];
                        }
                    }

                    return table[texData[(base + (uint32_t)tt * (uint32_t)rowTexels + (uint32_t)ss) & texMask]];
                };

                uint32_t texel;

                if (bilinear)
                {
                    int sfix = FastFloor((s * scale - 0.5f) * 256.0f);
                    int tfix = FastFloor((t * scale - 0.5f) * 256.0f);
                    int s0 = sfix >> 8, t0 = tfix >> 8;
                    uint32_t fs = (uint32_t)(sfix & 255), ft = (uint32_t)(tfix & 255);

                    // при увеличении соседние точки берут те же четыре текселя
                    if (s0 != lastS || t0 != lastT)
                    {
                        lastS = s0;
                        lastT = t0;
                        t00 = fetch(s0, t0);
                        t10 = fetch(s0 + 1, t0);
                        t01 = fetch(s0, t0 + 1);
                        t11 = fetch(s0 + 1, t0 + 1);
                    }

                    texel = Lerp(Lerp(t00, t10, fs), Lerp(t01, t11, fs), ft);
                }
                else
                {
                    texel = fetch(FastFloor(s * scale), FastFloor(t * scale));
                }

                if (tmuConfig)
                {
                    // В режиме опознания TMU возвращает конфигурацию вместо цвета текстуры.
                    texel = 0xFF000001u; // revision 1, один TMU, оба конфигурационных бита нулевые
                }

                int lr = (int)((texel >> 16) & 0xFF), lg = (int)((texel >> 8) & 0xFF), lb = (int)(texel & 0xFF), la = (int)(texel >> 24);

                if (texPass)
                {
                    tr = lr; tg = lg; tb = lb; ta = la;
                }
                else
                {
                    tr = tcombine(lr, la, tSel, tSub, tRev, tAdd, tInv);
                    tg = tcombine(lg, la, tSel, tSub, tRev, tAdd, tInv);
                    tb = tcombine(lb, la, tSel, tSub, tRev, tAdd, tInv);
                    ta = tcombine(la, la, taSel == 1 ? 3 : taSel, taSub, taRev, taAdd ? 2 : 0, taInv);
                }
            }

            // сложение цветов
            int orr, og, ob, oa;

            switch (rgbSel)
            {
            case 0: orr = ir; og = ig; ob = ib; break;
            case 1: orr = tr; og = tg; ob = tb; break;
            default: orr = (int)((c1 >> 16) & 0xFF); og = (int)((c1 >> 8) & 0xFF); ob = (int)(c1 & 0xFF); break;
            }

            switch (aSel)
            {
            case 0: oa = ia; break;
            case 1: oa = ta; break;
            case 2: oa = (int)(c1 >> 24); break;
            default: oa = 0; break;
            }

            if (chromaOn && ((((uint32_t)orr << 16) | ((uint32_t)og << 8) | (uint32_t)ob) == chroma))
            {
                continue;
            }

            int r, g, b, a;
            int la;

            switch (aLocalSel)
            {
            case 0: la = ia; break;
            case 1: la = (int)(c0 >> 24); break;
            case 2: la = (z >> 8) & 0xFF; break;
            default: la = 0; break;
            }

            if (ccPass)
            {
                r = orr; g = og; b = ob;
            }
            else
            {
                bool useColor0 = localOverride ? (ta & 0x80) != 0 : localColor0;
                int lr = useColor0 ? (int)((c0 >> 16) & 0xFF) : ir;
                int lg = useColor0 ? (int)((c0 >> 8) & 0xFF) : ig;
                int lb = useColor0 ? (int)(c0 & 0xFF) : ib;

                auto factorFor = [&](int local) { return ms == 1 ? local : ms == 2 ? oa : ms == 3 ? la : ms == 4 ? ta : 0; };
                auto addFor = [&](int local) { return add == 1 ? local : add == 2 ? la : 0; };

                r = combine(orr, lr, factorFor(lr), zo, sl, rv, addFor(lr), inv);
                g = combine(og, lg, factorFor(lg), zo, sl, rv, addFor(lg), inv);
                b = combine(ob, lb, factorFor(lb), zo, sl, rv, addFor(lb), inv);
            }

            if (caPass)
            {
                a = oa;
            }
            else
            {
                int fa = msa == 1 ? la : msa == 2 ? oa : msa == 3 ? la : msa == 4 ? ta : 0;

                a = combine(oa, la, fa, zoa, sla, rva, adda ? la : 0, inva);
            }

            if (alphaTest && !Compare(alphaFunc, a, alphaRef))
            {
                continue;
            }

            int preR = r, preG = g, preB = b;

            if (fogOn)
            {
                int fr = (int)((fogColor >> 16) & 0xFF), fg = (int)((fogColor >> 8) & 0xFF), fb = (int)(fogColor & 0xFF);

                if (fog & 0x20)
                {
                    r = Clamp255(r + fr);
                    g = Clamp255(g + fg);
                    b = Clamp255(b + fb);
                }
                else
                {
                    int blend;

                    if (fog & 0x08) blend = ia;
                    else if (fog & 0x10) blend = (z >> 8) & 0xFF;
                    else
                    {
                        int wf = WFloat(p[PW]);
                        int idx = (wf >> 10) & 63;
                        uint32_t entry = reg[RegFogTable / 4 + idx / 2] >> (16 * (idx & 1));

                        blend = Clamp255((int)(entry & 0xFF) + (((int)((entry >> 8) & 0xFF) * ((wf >> 2) & 0xFF)) >> 8));
                    }

                    if (fog & 0x02) { fr = 0; fg = 0; fb = 0; }
                    if (!(fog & 0x04)) { fr -= r; fg -= g; fb -= b; }

                    fr = (fr * (blend + 1)) >> 8;
                    fg = (fg * (blend + 1)) >> 8;
                    fb = (fb * (blend + 1)) >> 8;

                    if (fog & 0x04) { r = Clamp255(fr); g = Clamp255(fg); b = Clamp255(fb); }
                    else { r = Clamp255(r + fr); g = Clamp255(g + fg); b = Clamp255(b + fb); }
                }
            }

            if (blending)
            {
                int dr, dg, db;
                From565(line[x], dr, dg, db);
                const int da = 255;

                auto srcFactor = [&](int dst) {
                    switch (sf) { case 0: return 0; case 1: return a; case 2: return dst; case 3: return da; case 4: return 255;
                        case 5: return 255 - a; case 6: return 255 - dst; case 7: return 255 - da; case 15: return std::min(a, 255 - da); default: return 255; } };
                auto dstFactor = [&](int src, int pre) {
                    switch (df) { case 0: return 0; case 1: return a; case 2: return src; case 3: return da; case 4: return 255;
                        case 5: return 255 - a; case 6: return 255 - src; case 7: return 255 - da; case 15: return pre; default: return 0; } };
                const int fixedSrc = srcPerChannel ? 0 : srcFactor(0) + 1;
                const int fixedDst = dstPerChannel ? 0 : dstFactor(0, 0) + 1;
                auto mix = [&](int sv, int dv, int pre) {
                    const int fs = srcPerChannel ? srcFactor(dv) + 1 : fixedSrc;
                    const int fd = dstPerChannel ? dstFactor(sv, pre) + 1 : fixedDst;

                    return Clamp255(((sv * fs) >> 8) + ((dv * fd) >> 8));
                };

                r = mix(r, dr, preR);
                g = mix(g, dg, preG);
                b = mix(b, db, preB);
            }

            if (writeColor)
            {
                line[x] = (fbz & 0x100) ? Dither565(r, g, b, x, y) : To565(r, g, b);
            }

            if (writeDepth)
            {
                zline[x] = (uint16_t)depthValue;
            }

            count++;
        }
    }

    drawn += count;
    };

    // маленькие треугольники — в своём потоке (раздача по потокам дороже самой работы)
    double area = std::fabs((v[1].x - v[0].x) * (v[2].y - v[0].y) - (v[2].x - v[0].x) * (v[1].y - v[0].y)) * 0.5;

    if (ownRows)
    {
        rows(0, 1);
    }
    else if (area >= 4096.0 && yEnd - yStart >= 16)
    {
        RasterPool::Get().Run(rows);
    }
    else
    {
        rows(0, 1);
    }

    pixelsOut += drawn.load();
}


// ---------------- экран и снимки ----------------

void PcVoodoo::Render(uint32_t* pixels, int& outWidth, int& outHeight) const
{
    Flush();

    outWidth = width;
    outHeight = height;

    const uint16_t* src = color[front].data();

    for (int y = 0; y < height; y++)
    {
        for (int x = 0; x < width; x++)
        {
            int r, g, b;
            From565(src[(size_t)y * Stride + x], r, g, b);
            pixels[(size_t)y * width + x] = 0xFF000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
        }
    }
}


void PcVoodoo::Snapshot(PcState& s)
{
    ForgetTexelTables();

    s.Tag(0x56444F31);
    s.Pod(reg);
    s.Pod(ax); s.Pod(ay); s.Pod(bx); s.Pod(by); s.Pod(cx); s.Pod(cy);
    s.Pod(start); s.Pod(ddx); s.Pod(ddy);
    s.Vec(color[0]);
    s.Vec(color[1]);
    s.Vec(depth);
    s.Pod(front);
    s.Pod(width);
    s.Pod(height);
    s.Vec(tex);
    s.Pod(palette);
    s.Pod(dacReg);
    s.Pod(dacRead);
}


// ---------------- самотест ----------------

namespace
{
    uint32_t Bits(float f)
    {
        uint32_t v;
        std::memcpy(&v, &f, 4);
        return v;
    }

    bool SaveBmp(const std::string& path, const uint32_t* px, int w, int h)
    {
        FILE* f = nullptr;

        if (fopen_s(&f, path.c_str(), "wb") != 0 || !f)
        {
            return false;
        }

        uint32_t size = 54 + (uint32_t)w * h * 4;
        uint8_t hdr[54] = { 0x42, 0x4D };
        std::memcpy(hdr + 2, &size, 4);
        hdr[10] = 54; hdr[14] = 40;
        int32_t hh = -h;
        std::memcpy(hdr + 18, &w, 4);
        std::memcpy(hdr + 22, &hh, 4);
        hdr[26] = 1; hdr[28] = 32;
        std::fwrite(hdr, 1, 54, f);
        std::fwrite(px, 4, (size_t)w * h, f);
        std::fclose(f);
        return true;
    }

    // плоскость значения по трём вершинам: v = v0 + dx*(x-x0) + dy*(y-y0)
    void Plane(const double* x, const double* y, const double* v, double& dx, double& dy)
    {
        double det = (x[1] - x[0]) * (y[2] - y[0]) - (x[2] - x[0]) * (y[1] - y[0]);

        dx = ((v[1] - v[0]) * (y[2] - y[0]) - (v[2] - v[0]) * (y[1] - y[0])) / det;
        dy = ((v[2] - v[0]) * (x[1] - x[0]) - (v[1] - v[0]) * (x[2] - x[0])) / det;
    }

    // треугольник через float-регистры: значения в вершинах vals[вершина][параметр R G B Z A S T W]
    void DrawFloat(PcVoodoo& v, const double* x, const double* y, const double vals[3][8])
    {
        const float bias = 786432.0f;
        v.Write32(0x088, Bits((float)x[0] + bias)); v.Write32(0x08C, Bits((float)y[0] + bias));
        v.Write32(0x090, Bits((float)x[1] + bias)); v.Write32(0x094, Bits((float)y[1] + bias));
        v.Write32(0x098, Bits((float)x[2] + bias)); v.Write32(0x09C, Bits((float)y[2] + bias));

        for (int p = 0; p < 8; p++)
        {
            double pv[3] = { vals[0][p], vals[1][p], vals[2][p] };
            double dx, dy;

            Plane(x, y, pv, dx, dy);
            v.Write32(0x0A0 + 4 * p, Bits((float)pv[0]));
            v.Write32(0x0C0 + 4 * p, Bits((float)dx));
            v.Write32(0x0E0 + 4 * p, Bits((float)dy));
        }

        v.Write32(0x100, 0);
    }
}


int PcVoodooSelfTest(const char* outFolder)
{
    PcConfig cfg;
    cfg.ramMb = 16;
    cfg.postDelayMs = 0;
    cfg.voodoo = true;

    auto machine = std::make_unique<PcMachine>(cfg);
    PcVoodoo& v = machine->voodoo;
    int failures = 0;

    v.Reset();

    // видео 640x480, Voodoo показывает кадр
    v.Write32(0x20C, 639 | (480u << 16));
    v.Write32(0x210, 1);

    // очистка заднего буфера: тёмно-синий, глубина FFFF
    v.Write32(0x118, (0u << 16) | 640);
    v.Write32(0x11C, (0u << 16) | 480);
    v.Write32(0x148, 0x00102040);
    v.Write32(0x130, 0xFFFF);
    v.Write32(0x110, 0x0001 | 0x0200 | 0x0400 | (1u << 14));     // обрезка, запись цвета и глубины, задний буфер
    v.Write32(0x124, 0);

    // 1. Гуро + Z: красно-зелёно-синий треугольник и перекрывающий его серый ближе (z меньше)
    v.Write32(0x104, 0x0000);                                   // цвет = итерированный RGB
    v.Write32(0x110, 0x0001 | 0x0200 | 0x0400 | (1u << 14) | 0x10 | (1u << 5));     // + тест глубины «меньше»

    {
        double x[3] = { 320, 80, 560 }, y[3] = { 40, 440, 440 };
        double vals[3][8] = { { 255, 0, 0, 30000, 255, 0, 0, 1 }, { 0, 255, 0, 30000, 255, 0, 0, 1 }, { 0, 0, 255, 30000, 255, 0, 0, 1 } };
        DrawFloat(v, x, y, vals);
    }

    {
        double x[3] = { 200, 120, 520 }, y[3] = { 200, 380, 300 };
        double vals[3][8] = { { 200, 200, 200, 10000, 255, 0, 0, 1 }, { 200, 200, 200, 10000, 255, 0, 0, 1 }, { 200, 200, 200, 50000, 255, 0, 0, 1 } };
        DrawFloat(v, x, y, vals);
    }

    v.Write32(0x128, 0);        // показать

    std::vector<uint32_t> px(640 * 480);
    int w = 0, h = 0;

    v.Render(px.data(), w, h);

    std::string out = outFolder ? outFolder : ".";

    SaveBmp(out + "/voodoo_gouraud.bmp", px.data(), w, h);

    // проверки: вершина A — красная, фон — тёмно-синий, серый перекрыл ближнюю часть
    auto at = [&](int x, int y) { return px[(size_t)y * 640 + x]; };

    if (w != 640 || h != 480) { std::printf("voodoo: video size %dx%d\n", w, h); failures++; }
    if (((at(320, 60) >> 16) & 0xFF) < 180) { std::printf("voodoo: gouraud top is not red (%08X)\n", at(320, 60)); failures++; }
    if (at(5, 5) != 0xFF102040 && (at(5, 5) & 0xF8F8F8) != (0x102040 & 0xF8FCF8)) { std::printf("voodoo: fastfill background %08X\n", at(5, 5)); failures++; }
    if (((at(180, 340) >> 8) & 0xFF) < 150 || ((at(180, 340) >> 16) & 0xFF) < 150) { std::printf("voodoo: near grey triangle missing (%08X)\n", at(180, 340)); failures++; }

    // 2. Текстура 64x64 RGB565 (шахматка + полосы), билинейная, с перспективой
    v.Write32(0x110, 0x0001 | 0x0200 | 0x0400 | (1u << 14));
    v.Write32(0x124, 0);

    uint32_t tlod = (8u) | (8u << 6);           // LOD 2 (64 точки): 4.2 -> 2.0
    uint32_t tmode = 1 | 0x04 | 0x02 | (10u << 8) | (1u << 12) | (1u << 18) | (1u << 21) | (1u << 27);   // перспектива, билинейка, 565, свой цвет/альфа

    v.Write32(0x304, tlod);
    v.Write32(0x300, tmode);
    v.Write32(0x30C, 0);

    // уровень 2 начинается после уровней 0 и 1: base 0 -> lodOffset[2] = 256*256*2 + 128*128*2
    for (uint32_t t = 0; t < 64; t++)
    {
        for (uint32_t s = 0; s < 64; s += 2)
        {
            uint16_t texel[2];

            for (int i = 0; i < 2; i++)
            {
                uint32_t ss = s + (uint32_t)i;
                bool check = ((ss / 8) + (t / 8)) & 1;
                int r = check ? 255 : 40, g = check ? 220 : (int)(ss * 4), b = check ? 40 : (int)(t * 4);

                texel[i] = To565(r, g, b);
            }

            uint32_t dw = (2u << 15) | (t << 7) | (s >> 1);
            v.Write32(0x800000 + dw * 4, (uint32_t)texel[0] | ((uint32_t)texel[1] << 16));
        }
    }

    v.Write32(0x104, 0x0001 | (1u << 27));      // цвет = текстура

    {
        // перспективный четырёхугольник (два треугольника): верх дальше (w меньше)
        double xq[4] = { 220, 420, 600, 40 }, yq[4] = { 80, 80, 440, 440 };
        double wq[4] = { 0.4, 0.4, 1.0, 1.0 };
        double sq[4] = { 0, 256, 256, 0 }, tq[4] = { 0, 0, 256, 256 };

        int tris[2][3] = { { 0, 1, 2 }, { 0, 2, 3 } };

        for (auto& tri : tris)
        {
            double x[3], y[3], vals[3][8];

            for (int k = 0; k < 3; k++)
            {
                int q = tri[k];
                x[k] = xq[q];
                y[k] = yq[q];
                double wv = wq[q];
                double row[8] = { 255, 255, 255, 20000, 255, sq[q] * wv, tq[q] * wv, wv };
                std::memcpy(vals[k], row, sizeof(row));
            }

            DrawFloat(v, x, y, vals);
        }
    }

    v.Write32(0x128, 0);
    v.Render(px.data(), w, h);
    SaveBmp(out + "/voodoo_texture.bmp", px.data(), w, h);

    // в середине — точки текстуры (не фон)
    if ((at(320, 300) & 0xFFFFFF) == (at(5, 5) & 0xFFFFFF)) { std::printf("voodoo: textured quad missing (%08X)\n", at(320, 300)); failures++; }

    // 3. Туман (по альфе) и альфа-смешение половинной прозрачности поверх текстуры
    v.Write32(0x12C, 0x00C0C0C0);
    v.Write32(0x108, 0x01 | 0x08);              // туман по итерированной альфе
    v.Write32(0x10C, 0x10 | (1u << 8) | (5u << 12));     // смешение: src*a + dst*(1-a)
    v.Write32(0x104, 0x0000);

    {
        double x[3] = { 100, 540, 320 }, y[3] = { 150, 150, 400 };
        double vals[3][8] = { { 255, 255, 0, 0, 0, 0, 0, 1 }, { 255, 255, 0, 0, 128, 0, 0, 1 }, { 255, 255, 0, 0, 255, 0, 0, 1 } };
        DrawFloat(v, x, y, vals);
    }

    v.Write32(0x108, 0);
    v.Write32(0x10C, 0);
    v.Write32(0x128, 0);
    v.Render(px.data(), w, h);
    SaveBmp(out + "/voodoo_fog_alpha.bmp", px.data(), w, h);

    // LFB: запись точки 565 и чтение обратно
    v.Write32(0x114, 0x0000 | (0u << 4) | (0u << 6));        // запись 565 в передний, чтение переднего
    v.Write32(0x400000 + 10 * 2048 + 20 * 2, 0xF800F800);
    uint32_t back = v.Read32(0x400000 + 10 * 2048 + 20 * 2);

    if (back != 0xF800F800) { std::printf("voodoo: lfb readback %08X\n", back); failures++; }

    uint32_t status = v.Read32(0);

    if ((status & 0x3F) != 0x3F || (status & 0x80)) { std::printf("voodoo: status %08X\n", status); failures++; }

    // скорость: полноэкранные текстурированные треугольники (перспектива, билинейка, Z) — как сцена игры
    {
        v.Write32(0x110, 0x0001 | 0x0200 | 0x0400 | (1u << 14) | 0x10 | (3u << 5));
        v.Write32(0x104, 0x0001 | (1u << 27));
        v.Write32(0x300, tmode);

        uint64_t before = v.pixelsOut;
        auto t0 = std::chrono::steady_clock::now();
        int frames = 30;

        for (int f = 0; f < frames; f++)
        {
            v.Write32(0x124, 0);

            for (int layer = 0; layer < 3; layer++)
            {
                double zl = 40000.0 - layer * 10000.0;
                double xq[4] = { 0, 640, 640, 0 }, yq[4] = { 0, 0, 480, 480 };
                double wq[4] = { 0.5, 0.5, 1.0, 1.0 };
                double sq[4] = { 0, 512, 512, 0 }, tq[4] = { 0, 0, 512, 512 };
                int tris[2][3] = { { 0, 1, 2 }, { 0, 2, 3 } };

                for (auto& tri : tris)
                {
                    double x[3], y[3], vals[3][8];

                    for (int k = 0; k < 3; k++)
                    {
                        int q = tri[k];
                        x[k] = xq[q];
                        y[k] = yq[q];
                        double row[8] = { 255, 255, 255, zl, 255, sq[q] * wq[q], tq[q] * wq[q], wq[q] };
                        std::memcpy(vals[k], row, sizeof(row));
                    }

                    DrawFloat(v, x, y, vals);
                }
            }

            v.Write32(0x128, 0);
        }

        double sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        double mpix = (double)(v.pixelsOut - before) / sec / 1e6;

        std::printf("voodoo speed: %.1f Mpixel/s textured (%.1f frames/s at 640x480 with 3x overdraw)\n", mpix, frames / sec);
    }

    // скорость как в игре: тысячи мелких треугольников (стена HL: сетка 20x20, перспектива,
    // второй проход — смешивание со светом), все в потоке процессора
    {
        v.Write32(0x110, 0x0001 | 0x0200 | 0x0400 | (1u << 14) | 0x10 | (3u << 5));
        v.Write32(0x104, 0x0001 | (1u << 27));
        v.Write32(0x300, tmode);

        // два замера: только рисование и с работой процессора гостя между треугольниками (код игры и драйвера)
        for (int guestUs = 0; guestUs <= 8; guestUs += 8)
        {
        uint64_t before = v.pixelsOut, trisBefore = v.triangles;
        auto t0 = std::chrono::steady_clock::now();
        int frames = 40;

        for (int f = 0; f < frames; f++)
        {
            v.Write32(0x124, 0);

            for (int pass = 0; pass < 2; pass++)
            {
                v.Write32(0x10C, pass ? (0x10u | (2u << 8) | (1u << 12)) : 0);      // второй проход: source = dst * tex

                for (int cy = 0; cy < 24; cy++)
                {
                    for (int cx = 0; cx < 32; cx++)
                    {
                        double x0 = cx * 20.0, y0 = cy * 20.0, zl = 40000.0 - pass * 100.0;
                        double wq[4], xq[4] = { x0, x0 + 20, x0 + 20, x0 }, yq[4] = { y0, y0, y0 + 20, y0 + 20 };
                        double sq[4] = { x0, x0 + 20, x0 + 20, x0 }, tq[4] = { y0, y0, y0 + 20, y0 + 20 };

                        for (int k = 0; k < 4; k++) wq[k] = 0.5 + yq[k] / 960.0;

                        int tris[2][3] = { { 0, 1, 2 }, { 0, 2, 3 } };

                        for (auto& tri : tris)
                        {
                            double x[3], y[3], vals[3][8];

                            for (int k = 0; k < 3; k++)
                            {
                                int q = tri[k];
                                x[k] = xq[q];
                                y[k] = yq[q];
                                double row[8] = { 255, 200, 160, zl, 255, sq[q] * wq[q], tq[q] * wq[q], wq[q] };
                                std::memcpy(vals[k], row, sizeof(row));
                            }

                            DrawFloat(v, x, y, vals);

                            if (guestUs)
                            {
                                auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(guestUs);

                                while (std::chrono::steady_clock::now() < until)
                                {
                                }
                            }
                        }
                    }
                }
            }

            v.Write32(0x128, 0);
        }

        v.Write32(0x10C, 0);

        double sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();

        std::printf("voodoo game-like, guest %d us per triangle: %.1f Mpixel/s, %.0f triangles/s, %.1f frames/s\n", guestUs, (double)(v.pixelsOut.load() - before) / sec / 1e6,
            (double)(v.triangles - trisBefore) / sec, frames / sec);
        }
    }

    // --- опознание конфигурации Glide (initvg/info.c initSumTables): сплошной треугольник цветом C1
    // в передний буфер, затем чтение 4x4 точек через LFB. Если читаются нули, драйвер пишет
    // «non-unique r/b_sum=0x000» и не может определить память TMU (HL падает с mipmap 2 Mbyte).
    {
        v.Reset();
        v.Write32(0x20C, 639 | (480u << 16));
        v.Write32(0x210, 1);
        v.Write32(0x104, 2);                    // fbzColorPath: RGBSEL_C1, CC_PASS
        v.Write32(0x110, 0x300);                // fbzMode: ENDITHER|RGBWRMASK, передний буфер
        v.Write32(0x114, 0);                    // lfbMode: чтение переднего буфера, 565

        for (uint32_t color : { 0u, 1u, 128u, 255u })
        {
            v.Write32(0x148, color * 0x010101);

            // вершины 12.4: (0,0) (36,0) (0,36), S/T/W = 0, dsdx = dtdy = 1.0
            v.Write32(0x008, 0); v.Write32(0x00C, 0);
            v.Write32(0x010, 36 << 4); v.Write32(0x014, 0);
            v.Write32(0x018, 0); v.Write32(0x01C, 36 << 4);
            v.Write32(0x034, 0); v.Write32(0x038, 0); v.Write32(0x03C, 0);
            v.Write32(0x054, 1 << 18); v.Write32(0x058, 0); v.Write32(0x05C, 0);
            v.Write32(0x074, 0); v.Write32(0x078, 1 << 18); v.Write32(0x07C, 0);
            v.Write32(0x080, 0);

            uint32_t rs = 0, gs = 0, bs = 0;

            for (int ry = 0; ry < 4; ry++)
            {
                for (int rx = 0; rx < 2; rx++)
                {
                    uint32_t pair = v.Read32(0x400000 + (uint32_t)(ry * 2048 + rx * 4));

                    for (int k = 0; k < 2; k++)
                    {
                        uint32_t p = (pair >> (16 * k)) & 0xFFFF;
                        rs += ((p >> 11) & 0x1F) << 3;
                        gs += ((p >> 5) & 0x3F) << 2;
                        bs += (p & 0x1F) << 3;
                    }
                }
            }

            std::printf("voodoo detect: color %3u -> r %03X g %03X b %03X\n", color, rs, gs, bs);

            if (color && !rs)
            {
                std::printf("voodoo: detect readback is black (Glide initSumTables fails)\n");
                failures++;
            }
        }
    }

    std::printf("voodoo: %llu triangles, %llu pixels, %d failures; images in %s\n", (unsigned long long)v.triangles,
        (unsigned long long)v.pixelsOut, failures, out.c_str());

    return failures;
}
