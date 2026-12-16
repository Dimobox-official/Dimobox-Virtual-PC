#pragma once

#include <atomic>
#include <cstdint>

namespace AndroidPresentMeter
{
    // The Android process runs one VM at a time. Sample a monotonic count
    // across VM/painter restarts without sharing device state or GL locks.
    inline std::atomic<uint32_t> submissions{0};
    inline void Record() { submissions.fetch_add(1, std::memory_order_relaxed); }

    struct Window
    {
        uint32_t previous = submissions.load(std::memory_order_relaxed);
        bool seen = false;

        // A negative value hides the 3D counter on VMs using only 2D.
        int Rate(double seconds)
        {
            if (seconds <= 0.0) return -1;
            const uint32_t now = submissions.load(std::memory_order_relaxed);
            const uint32_t delta = now - previous;
            previous = now;
            seen |= delta != 0;
            return seen ? int(delta / seconds + 0.5) : -1;
        }
    };
}
