#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace AndroidFrame
{
    struct Rows
    {
        int first, end;
    };

    // Coverage is conservative. Every skipped row was compared in full.
    // A small fixed limit bounds driver calls on noisy or interlaced frames.
    struct Damage
    {
        static constexpr int MaxBands = 8;
        Rows bands[MaxBands]{};
        int count = 0;

        static Damage Full(int height)
        {
            return { { {0, height} }, 1 };
        }

        Rows bounds() const
        {
            return count ? Rows{bands[0].first, bands[count - 1].end} : Rows{};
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
            if (row > run) changed.bands[changed.count++] = {run, row};
            run = row + chunk;
            if (changed.count == Damage::MaxBands - 1) break;
        }
        changed.bands[changed.count++] = {run, end};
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
        return changed;
    }

    inline void Copy(const uint8_t* src, size_t pitch, uint32_t* dest, int width, const Damage& damage)
    {
        const size_t rowBytes = size_t(width) * 4;
        for (int i = 0; i < damage.count; ++i)
        {
            const auto [first, end] = damage.bands[i];
            if (pitch == rowBytes)
                std::memcpy(dest + size_t(first) * width, src + size_t(first) * pitch, (end - first) * rowBytes);
            else
                for (int row = first; row < end; ++row)
                    std::memcpy(dest + size_t(row) * width, src + size_t(row) * pitch, rowBytes);
        }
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
