#pragma once

#include "PcSvga3d.h"
#include "AndroidPresentMeter.h"
#include <chrono>
#include <cstdio>
#include <cstring>
#include <initializer_list>

// Use the same command decoder with real GLES or DIMOBOX_SVGA3D_SOFT=1.
static int TestGpuSurfaces()
{
    struct Host final : PcSvga3dHost
    {
        std::recursive_mutex lock;
        std::vector<uint32_t> frame = std::vector<uint32_t>(1280 * 720);
        uint32_t mem[64] = {};
        bool Svga3dRead(uint32_t, uint32_t offset, void* out, uint32_t len) override
        {
            if (offset > sizeof(mem) || len > sizeof(mem) - offset) return false;
            std::memcpy(out, reinterpret_cast<uint8_t*>(mem) + offset, len);
            return true;
        }
        bool Svga3dWrite(uint32_t, uint32_t offset, const void* in, uint32_t len) override
        {
            if (offset > sizeof(mem) || len > sizeof(mem) - offset) return false;
            std::memcpy(reinterpret_cast<uint8_t*>(mem) + offset, in, len);
            return true;
        }
        bool Svga3dScreen(Screen& s) override
        {
            s = {reinterpret_cast<uint8_t*>(frame.data()), 1280 * 4, 1280, 720};
            return true;
        }
        std::recursive_mutex& Svga3dScreenLock() override { return lock; }
    } host;
    PcSvga3d gpu(host);
    AndroidPresentMeter::Window meter;
    auto cmd = [&](uint32_t id, std::initializer_list<uint32_t> b) {
        gpu.Command(id, b.begin(), uint32_t(b.size() * 4));
    };
    auto define = [&](uint32_t id, uint32_t fmt, uint32_t w, uint32_t h) {
        cmd(1040,{id,32,fmt,1,0,0,0,0,0,w,h,1});
    };
    auto dma = [&](uint32_t id, uint32_t dir, uint32_t w, uint32_t h, uint32_t pitch) {
        cmd(1044,{0xFFFFFFFE,0,pitch,id,0,0,dir,0,0,0,w,h,1,0,0,0});
    };
    auto target = [&](uint32_t id) { cmd(1050,{1,2,id,0,0}); };
    auto clear = [&](uint32_t c) { cmd(1057,{1,1,c,0,0}); };
    auto present = [&](uint32_t id, uint32_t w, uint32_t h) { cmd(1058,{id,0,0,w,h,0,0}); };
    int errors = 0;
    auto check = [&](bool ok, const char* name) {
        std::printf("%s %s\n", ok ? "PASS" : "FAIL", name);
        if (!ok) ++errors;
    };
    cmd(1045,{1});
    define(1,2,4,4);
    for (unsigned i = 0; i < 16; ++i) host.mem[i] = i + 1;
    dma(1,1,4,4,16);
    cmd(1042,{1,0,0,1,0,0,1,1,0,3,3,1,0,0,0});
    dma(1,2,4,4,16);
    check(host.mem[5] == 1 && host.mem[10] == 6 && host.mem[15] == 11 && host.mem[12] == 13,"overlapping rows");
    define(2,19,7,5); define(3,19,7,5);
    for (unsigned i = 0; i < 16; ++i) host.mem[i] = 0x12130000u + i;
    dma(2,1,7,5,32);
    cmd(1042,{2,0,0,3,0,0,0,0,0,7,5,1,0,0,0});
    std::memset(host.mem,0,sizeof(host.mem));
    dma(3,2,7,5,32);
    bool ok = true;
    for (unsigned i = 0; i < 16; ++i) ok &= host.mem[i] == 0x12130000u + i;
    check(ok, "DXT5 edge blocks");
    for (uint32_t fmt = 1; fmt <= 6; ++fmt)
    {
        define(4,fmt,5,3);
        target(4);
        clear(0xFFFF00FFu);
        host.frame[1282] = 0;
        present(4,5,3);
        check(host.frame[1282] == 0xFFFF00FFu, "16/32-bit clear and present");
    }
    define(5,2,2,1); define(6,2,3,1);
    host.mem[0] = 0xFFFF0000u; host.mem[1] = 0xFF0000FFu;
    dma(5,1,2,1,8);
    cmd(1043,{5,0,0,6,0,0,0,0,0,2,1,1,0,0,0,3,1,1,1});
    present(6,3,1);
    check(host.frame[0] == 0xFFFF0000u && host.frame[2] == 0xFF0000FFu &&
          (host.frame[1] & 0xFF00FF00u) == 0xFF000000u &&
          ((host.frame[1] >> 16) & 255) >= 127 && ((host.frame[1] >> 16) & 255) <= 128 &&
          (host.frame[1] & 255) >= 127 && (host.frame[1] & 255) <= 128, "linear StretchRect");
    cmd(1043,{5,0,0,1,0,0,0,0,0,2,1,1,0,0,0,4,4,1,0});
    present(1,4,4);
    check(host.frame[1281] == 0xFFFF0000u && host.frame[1282] == 0xFF0000FFu, "point StretchRect");
    for (uint32_t width : {800u,1280u})
    {
        const uint32_t height = width == 800 ? 600 : 720;
        define(7,2,width,height);
        target(7);
        auto iteration = [&](uint32_t n) {
            clear(0xFF335500u + n);
            present(7,width,height);
            return host.frame[1280*(height-1)+width-1] == 0xFF335500u + n;
        };
        for (unsigned i = 0; i < 4; ++i) iteration(i);
        const auto start = std::chrono::steady_clock::now();
        bool correct = true;
        for (unsigned i = 1; i <= 36; ++i) correct &= iteration(i);
        const auto elapsed = std::chrono::steady_clock::now() - start;
        check(correct, "clear/readback/present including final pixel");
        std::printf("SURFACE,%u,%u,36,%.5f ms per operation\n", width,height,
            std::chrono::duration<double,std::milli>(elapsed).count()/36);
    }
    check(meter.Rate(1.0) == 88 && meter.Rate(1.0) == 0, "3D command rate and idle");
    std::printf("GPU readbacks %llu, failures %d\n", (unsigned long long)gpu.syncs, errors);
    gpu.Reset();
    return errors ? 1 : 0;
}
