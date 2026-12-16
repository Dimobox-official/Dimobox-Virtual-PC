#pragma once
#include <cstdint>

// Low RAM ends at 3 GiB. Keep the existing BAR0 address for older sizes.
// The 512 MiB aperture needs 512 MiB alignment and must end below the
// other PCI devices, APIC and BIOS. A VMware FIFO follows the aperture.
constexpr uint32_t PcFramebufferBase(uint32_t bytes)
{
    return bytes > (256u << 20) ? 0xC0000000u : 0xE0000000u;
}

constexpr int PcMaxFrameWidth = 3840;
constexpr int PcMaxFrameHeight = 2400;
constexpr unsigned PcMaxVramMb = sizeof(void*) == 4 ? 128u : 512u;
