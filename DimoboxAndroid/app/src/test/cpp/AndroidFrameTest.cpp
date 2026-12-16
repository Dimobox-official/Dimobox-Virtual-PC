// Host test. Compile with a C++17 or newer compiler. No Android libraries required.
#include "../../main/cpp/AndroidFrame.h"
#include "../../main/cpp/AndroidPresentMeter.h"
#include <cassert>
#include <cstdio>
#include <random>
#include <vector>

namespace
{
    using namespace AndroidFrame;

    void Check(int width, int height, int padding, int rounds)
    {
        std::mt19937 rng(12345);
        const size_t pitch = size_t(width) * 4 + padding;
        std::vector<uint32_t> shown(size_t(width) * height, 0xFFAABBCC);
        std::vector<uint32_t> expected = shown;
        std::vector<uint8_t> vram((height - 1) * pitch + size_t(width) * 4 + 1);
        auto* src = vram.data() + 1; // unaligned start, no padding after final row
        size_t sparseBytes = 0;
        for (int step = 0; step < rounds; ++step)
        {
            if (step == 1) {
                expected.front() ^= 1;
                expected.back() ^= 0x100;
            } else if (step == 2) {
                for (auto& pixel : expected) pixel ^= 0x00010203;
            } else if (step == 3) {
                for (int y = 0; y < height; y += 96) expected[size_t(y) * width] ^= 0x10203;
            } else if (step > 3 && step % 5) {
                const int changes = 1 + rng() % 80;
                for (int i = 0; i < changes; ++i) expected[rng() % expected.size()] ^= rng();
            }
            for (int y = 0; y < height; ++y)
            {
                std::memcpy(src + pitch * y, expected.data() + size_t(y) * width, size_t(width) * 4);
                if (y + 1 < height) std::memset(src + pitch * y + size_t(width) * 4, step, padding);
            }
            const auto update = Compare(src, pitch, shown.data(), width, height);
            assert((update.count == 0) == (expected == shown));
            assert(update.count <= Damage::MaxBands);
            int last = 0;
            for (int i = 0; i < update.count; ++i) {
                const auto [first, end] = update.bands[i];
                assert(first >= last && first < end && end <= height);
                last = end;
                if (step == 1) sparseBytes += size_t(end - first) * width * 4;
            }
            if (step == 2) assert(update.count == 1 && update.bounds().first == 0 && update.bounds().end == height);
            Copy(src, pitch, shown.data(), width, update);
            assert(expected == shown);
        }
        if (height >= 1024) {
            assert(sparseBytes == size_t(width) * 4 * 2);
            std::printf("%dx%d opposite corners: %zu / %zu bytes\n", width, height, sparseBytes, expected.size() * 4);
        }
    }

    void CheckWindow()
    {
        const uint32_t src[] = {0, 0x00ABCDEF, 0x00778899, 0x7F445566, 0, 0xFFAABBCC};
        std::vector<uint32_t> buf(12, 42);
        BlitRgbx(src, 2, 3, buf.data(), 4, 1, -3, 10, 2);
        assert(buf[1] == 0xFFEFCDAB && buf[5] == 0xFF665544);
        for (int i = 0; i < 12; ++i) if (i != 1 && i != 5) assert(buf[i] == 42);
        BlitRgbx(src, 2, 3, buf.data(), 4, -5, 0, 8, 8);
        assert(buf[0] == 0xFF000000 && buf[4] == 0xFF998877 && buf[9] == 0xFFCCBBAA);
        for (int i = 0; i < 12; ++i) if (i % 4 >= 2) assert(buf[i] == 42);
    }
}

int main()
{
    using namespace AndroidPresentMeter;
    submissions.store(UINT32_MAX - 10);
    Window guest;
    assert(guest.Rate(1.0) == -1);
    for (int i = 0; i < 90; ++i) Record();
    assert(guest.Rate(0.0) == -1 && guest.Rate(1.5) == 60);
    assert(guest.Rate(2.0) == 0);
    Window next;
    assert(next.Rate(1.0) == -1);
    std::puts("3D submission meter passed: elapsed time, wrap, idle, restart");
    assert(AndroidFrame::Fits(29, 1, 16, 3, 2));
    assert(!AndroidFrame::Fits(28, 1, 16, 3, 2));
    assert(!AndroidFrame::Fits(1024, 0, 7, 2, 1));
    assert(!AndroidFrame::Fits(UINT32_MAX, UINT32_MAX - 100, UINT32_MAX, 1, 2));
    CheckWindow();
    Check(1, 1, 3, 40);
    Check(3, 34, 0, 100);
    Check(11, 1400, 7, 200);
    Check(47, 1069, 0, 200);
    Check(3392, 2400, 0, 5);
    Check(3840, 2400, 48, 5);
    std::puts("Android frame tests passed");
}
