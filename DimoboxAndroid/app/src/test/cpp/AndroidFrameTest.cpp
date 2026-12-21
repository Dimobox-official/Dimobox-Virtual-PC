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
        std::vector<uint32_t> texture = shown, scratch;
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
                const auto [first, end, left, right] = update.bands[i];
                assert(first >= last && first < end && end <= height);
                assert(left >= 0 && left < right && right <= width);
                const auto bounds = update.bounds();
                assert(bounds.first <= first && bounds.end >= end && bounds.left <= left && bounds.right >= right);
                last = end;
                if (step == 1) sparseBytes += update.bands[i].pixels() * 4;
            }
            if (step == 2) assert(update.count == 1 && update.bounds().first == 0 && update.bounds().end == height);
            Copy(src, pitch, shown.data(), width, update);
            assert(expected == shown);
            for (int i = 0; i < update.count; ++i) {
                const auto rect = update.bands[i];
                const auto* data = Upload(shown.data(), width, rect, scratch);
                for (int y = rect.first; y < rect.end; ++y) {
                    std::memcpy(texture.data() + size_t(y) * width + rect.left, data,
                        size_t(rect.right - rect.left) * 4);
                    data += rect.right - rect.left;
                }
            }
            assert(texture == expected);
        }
        if (height >= 1024) {
            assert(sparseBytes <= size_t(width >= 64 ? 16 : width) * 4 * 2);
            std::printf("%dx%d opposite corners: %zu / %zu bytes\n", width, height, sparseBytes, expected.size() * 4);
        }
    }

    void CheckCursor(int width, int height)
    {
        std::vector<uint32_t> frame(size_t(width) * height, 0), old = frame;
        const auto* source = reinterpret_cast<const uint8_t*>(frame.data());
        size_t rows = 0, bytes = 0;
        for (int step = 0; step < 16; ++step) {
            const int x = 70 + 7 * step, y = 110 + 3 * step;
            if (step) for (int j = 0; j < 32; ++j)
                std::fill_n(frame.data() + (y - 3 + j) * width + x - 7, 32, 0);
            for (int j = 0; j < 32; ++j)
                std::fill_n(frame.data() + (y + j) * width + x, 32, ~0u);
            const auto update = Compare(source, width * 4, old.data(), width, height);
            for (int i = 0; i < update.count; ++i) {
                const auto rect = update.bands[i];
                rows += size_t(rect.end - rect.first) * width * 4;
                bytes += rect.pixels() * 4;
            }
            Copy(source, width * 4, old.data(), width, update);
            assert(old == frame);
        }
        assert(bytes * 10 < rows);
        std::printf("%dx%d 16 cursor updates: full rows %zu bytes, rectangles %zu bytes\n", width, height, rows, bytes);
    }

    void CheckScroll()
    {
        constexpr int w = 3392, h = 2400;
        std::vector<uint32_t> shown(size_t(w) * h, 0), current = shown;
        for (int y = 200; y < 2200; ++y)
            std::fill_n(current.data() + size_t(y) * w + 1103, 800, unsigned(y));
        current[size_t(2199) * w + 1055] = 4;
        const auto* src = reinterpret_cast<const uint8_t*>(current.data());
        auto damage = Compare(src, w * 4, shown.data(), w, h);
        assert(damage.count == 1 && damage.bounds().pixels() <= 880 * 2000);
        Copy(src, w * 4, shown.data(), w, damage);
        assert(current == shown);
        std::printf("Tall window upload: %zu / %zu bytes\n", damage.bounds().pixels() * 4, size_t(w) * 2000 * 4);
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
    CheckScroll();
    Check(1, 1, 3, 40);
    Check(3, 34, 0, 100);
    Check(11, 1400, 7, 200);
    Check(47, 1069, 0, 200);
    Check(64, 87, 0, 180);
    Check(137, 1031, 13, 190);
    Check(641, 143, 3, 240);
    CheckCursor(1024, 768);
    CheckCursor(1920, 1080);
    CheckCursor(3392, 2400);
    Check(3392, 2400, 0, 5);
    Check(3840, 2400, 48, 5);
    std::puts("Android frame tests passed");
}
