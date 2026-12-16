// Микротест Android. Связывается непосредственно с libdimobox.so нужной сборки.
// Используется файловая ветка PcState, но поток и данные целиком в ОЗУ.
#include "PcState.h"

#include <chrono>
#include <cstdlib>
#include <sys/mman.h>

namespace
{
    constexpr size_t Page = 4096;
    constexpr size_t Stride = 16;
    constexpr size_t Ram = size_t(2) << 30;
    constexpr size_t Count = Ram / Page / Stride;
    constexpr size_t Encoded = 16 + Count * (8 + Page);

    void Check(bool passed, const char* message)
    {
        if (!passed)
        {
            std::fprintf(stderr, "FAIL: %s\n", message);
            std::exit(1);
        }
    }

    uint8_t* Buffer(size_t bytes)
    {
        void* p = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        Check(p != MAP_FAILED, "mmap");
        return static_cast<uint8_t*>(p);
    }

    // Проверяем разметку формата и каждый записанный блок независимо от кода чтения.
    void Verify(const uint8_t* raw, const uint8_t* src)
    {
        auto index = [&raw]() {
            uint64_t value;
            std::memcpy(&value, raw, sizeof(value));
            raw += sizeof(value);
            return value;
        };
        Check(index() == Ram / Page, "page count");
        for (size_t n = 0; n < Count; ++n)
        {
            Check(index() == n * Stride, "page index");
            Check(!std::memcmp(src + n * Stride * Page, raw, Page), "page contents");
            raw += Page;
        }
        Check(index() == ~uint64_t(0), "end marker");
    }

    double Run(bool saving, uint8_t* ram, uint8_t* raw)
    {
        PcState state;
        state.saving = saving;
        state.fileSize = Encoded;
        // Лишний байт для завершающего нуля fmemopen в режиме записи.
        state.file = fmemopen(raw, Encoded + size_t(saving), saving ? "wb" : "rb");
        Check(state.file != nullptr, "fmemopen");
        std::setvbuf(state.file, nullptr, _IOFBF, 4 << 20);
        const auto start = std::chrono::steady_clock::now();
        state.Memory(ram, Ram);
        if (saving) Check(!std::fflush(state.file), "flush");
        const auto end = std::chrono::steady_clock::now();
        Check(state.ok && std::ftell(state.file) == long(Encoded), "snapshot stream");
        Check(saving || state.Left() == 0, "bytes remaining");
        Check(!std::fclose(state.file), "close");
        return std::chrono::duration<double, std::milli>(end - start).count();
    }
}

int main()
{
    static_assert(sizeof(size_t) == 8);
    uint8_t* src = Buffer(Ram);
    uint8_t* dst = Buffer(Ram);
    uint8_t* raw = Buffer(Encoded + 1);
    for (size_t n = 0; n < Count; ++n)
        std::memset(src + n * Stride * Page, int(n % 255 + 1), Page);

    // Первый проход прогревает таблицу страниц и выходной буфер.
    for (int pass = 0; pass <= 2; ++pass)
    {
        for (size_t n = 0; n < Count; ++n)
        {
            std::memset(dst + n * Stride * Page, 0, Page);
            // Старая грязная страница в каждом 2 МиБ и в самом конце ОЗУ.
            if (n % 32 == 0) dst[(n * Stride + 2) * Page - 1] = 77;
        }
        dst[Ram - 1] = 42;
        const double save = Run(true, src, raw);
        const double load = Run(false, dst, raw);
        Verify(raw, src);
        Check(!std::memcmp(dst, src, Ram), "restored RAM");
        if (pass) std::printf("save_ms=%.3f load_ms=%.3f bytes=%zu PASS\n", save, load, Encoded);
    }

    munmap(raw, Encoded + 1);
    munmap(dst, Ram);
    munmap(src, Ram);
    return 0;
}
