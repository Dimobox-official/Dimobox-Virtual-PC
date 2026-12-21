#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace AndroidFrame
{
    struct Rect
    {
        int first, end;
        int left, right;
        size_t pixels() const { return size_t(end - first) * (right - left); }
    };

    // Coverage is conservative. Every skipped row was compared in full.
    // A small fixed limit bounds driver calls on noisy or interlaced frames.
    struct Damage
    {
        static constexpr int MaxBands = 8;
        Rect bands[MaxBands]{};
        int count = 0;

        static Damage Full(int width, int height)
        {
            return { { {0, height, 0, width} }, 1 };
        }

        Rect bounds() const
        {
            if (!count) return {};
            Rect result = bands[0];
            result.end = bands[count - 1].end;
            for (int i = 1; i < count; ++i)
            {
                result.left = std::min(result.left, bands[i].left);
                result.right = std::max(result.right, bands[i].right);
            }
            return result;
        }
    };

    inline bool Fits(size_t size, uint32_t offset, uint32_t pitch, int width, int height)
    {
        if (width <= 0 || height <= 0 || uint64_t(width) * 4 > pitch) return false;
        return uint64_t(offset) + uint64_t(height - 1) * pitch + uint64_t(width) * 4 <= size;
    }

    inline Damage Compare(const uint8_t* src, size_t pitch, const uint32_t* previous, int width, int height)
    {
        const size_t rowBytes = size_t(width) * 4;
        auto equal = [&](int row, int rows) {
            if (pitch == rowBytes)
                return std::memcmp(src + size_t(row) * pitch, previous + size_t(row) * width, rows * rowBytes) == 0;
            for (int i = row; i < row + rows; ++i)
                if (std::memcmp(src + size_t(i) * pitch, previous + size_t(i) * width, rowBytes) != 0) return false;
            return true;
        };
        int first = 0, end = height;
        while (first < end && equal(first, 1)) ++first;
        if (first == end) return {};
        while (end > first + 1 && equal(end - 1, 1)) --end;

        // Avoid uploading a whole frame when a HUD and a cursor, for example,
        // move in opposite corners. A full-screen animation remains one upload.
        Damage changed;
        constexpr int chunk = 32;
        int run = first;
        for (int row = first + 1; row + chunk < end; row += chunk)
        {
            if (!equal(row, chunk)) continue;
            if (row > run) changed.bands[changed.count++] = {run, row, 0, width};
            run = row + chunk;
            if (changed.count == Damage::MaxBands - 1) break;
        }
        changed.bands[changed.count++] = {run, end, 0, width};
        // Tighten only the interior edges of sparse runs. In the common
        // full-frame case no additional row comparisons are needed.
        if (changed.count > 1)
        {
            for (int i = 0; i < changed.count; ++i)
            {
                auto& band = changed.bands[i];
                if (i > 0)
                    while (band.first + 1 < band.end && equal(band.first, 1)) ++band.first;
                if (i + 1 < changed.count)
                    while (band.first + 1 < band.end && equal(band.end - 1, 1)) --band.end;
            }
        }
        // Clip the sides of tall windows as well as cursors. Once a row has
        // established the bounds, verify each outside margin in one call.
        for (int i = 0; i < changed.count; ++i)
        {
            auto& band = changed.bands[i];
            if (width < 64) continue;
            int left = width, right = 0;
            for (int y = band.first; y < band.end && right - left <= width / 2; ++y)
            {
                const auto* row = src + size_t(y) * pitch;
                const auto* old = previous + size_t(y) * width;
                auto equalSpan = [&](int x, int n) {
                    return std::memcmp(row + size_t(x) * 4, old + x, size_t(n) * 4) == 0;
                };
                if (left && (left == width || !equalSpan(0, left)))
                {
                    int x = 0;
                    while (x + 256 <= left && equalSpan(x, 256)) x += 256;
                    while (x < left && equalSpan(x, std::min(16, left - x))) x += 16;
                    left = std::min(left, x);
                }
                if (right < width && (!right || !equalSpan(right, width - right)))
                {
                    int r = width;
                    while (r - 256 >= right && equalSpan(r - 256, 256)) r -= 256;
                    while (r > right && equalSpan(std::max(right, r - 16), std::min(16, r - right))) r -= 16;
                    right = std::max(right, r);
                }
            }
            // A racing guest can undo a change during the second scan.
            if (left < right && right - left <= width / 2)
            {
                band.left = left;
                band.right = right;
            }
        }
        return changed;
    }

    inline void Copy(const uint8_t* src, size_t pitch, uint32_t* dest, int width, const Damage& damage)
    {
        const size_t rowBytes = size_t(width) * 4;
        for (int i = 0; i < damage.count; ++i)
        {
            const auto [first, end, left, right] = damage.bands[i];
            if (pitch == rowBytes && left == 0 && right == width)
                std::memcpy(dest + size_t(first) * width, src + size_t(first) * pitch, (end - first) * rowBytes);
            else
                for (int row = first; row < end; ++row)
                    std::memcpy(dest + size_t(row) * width + left, src + size_t(row) * pitch + left * 4,
                        size_t(right - left) * 4);
        }
    }

    // ES 2.0 has no core unpack row length. Keep one reusable staging buffer
    // for narrow rectangles, and upload full rows directly.
    inline const uint32_t* Upload(const uint32_t* frame, int width, Rect rect, std::vector<uint32_t>& packed)
    {
        const auto* start = frame + size_t(rect.first) * width + rect.left;
        const int span = rect.right - rect.left;
        if (span == width || rect.end - rect.first == 1) return start;
        if (packed.size() < rect.pixels()) packed.resize(rect.pixels());
        for (int i = 0; i < rect.end - rect.first; ++i)
            std::memcpy(packed.data() + size_t(i) * span, start + size_t(i) * width, size_t(span) * 4);
        return packed.data();
    }

    // ANativeWindow may expand requested damage to repair an older buffer.
    // Both stride and the actual rectangle belong to the locked buffer.
    inline void BlitRgbx(const uint32_t* pixels, int width, int height, uint32_t* output,
        int stride, int left, int top, int right, int bottom)
    {
        left = std::max(0, left);
        right = std::min(width, right);
        bottom = std::min(height, bottom);
        for (int y = std::max(0, top); y < bottom; ++y)
        {
            const uint32_t* src = pixels + size_t(y) * width;
            uint32_t* dst = output + size_t(y) * stride;
            for (int x = left; x < right; ++x)
            {
                uint32_t p = src[x];
                dst[x] = 0xFF000000u | ((p & 0xFF) << 16) | (p & 0xFF00) | ((p >> 16) & 0xFF);
            }
        }
    }
}
