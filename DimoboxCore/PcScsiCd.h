#pragma once

#include <cstdint>

// Один и тот же ISO должен одинаково определяться в ATAPI и на AHA-1542.
// Буфер ответа предварительно обнулён, не менее 40 байт.
namespace PcScsiCd
{
    inline uint32_t Allocation(const uint8_t* cdb)
    {
        return cdb[0] == 0x1A ? cdb[4] : ((uint32_t)cdb[7] << 8) | cdb[8];
    }

    inline uint32_t ModeSense(const uint8_t* cdb, uint8_t* response)
    {
        bool ten = cdb[0] == 0x5A;
        uint8_t page = cdb[2] & 0x3F;
        uint32_t n = ten ? 8 : 4;
        if (page == 1 || page == 0x3F)
        {
            response[n] = 1;
            response[n + 1] = 10;
            n += 12;
        }
        if (page == 0x2A || page == 0x3F)
        {
            uint8_t* p = response + n;
            p[0] = 0x2A;
            p[1] = 0x12;
            p[4] = 0x71;
            p[6] = 0x29;
            p[8] = p[14] = 2;
            p[9] = p[15] = 0xC2; // 706 КБ/с (4x)
            p[10] = 1;
            p[12] = 2;
            n += 20;
        }
        response[ten ? 1 : 0] = uint8_t(n - (ten ? 2 : 1));
        response[ten ? 2 : 1] = 0x70;
        return n;
    }

    inline uint32_t ReadToc(const uint8_t* cdb, uint32_t sectors, uint8_t* response)
    {
        // Формат 0: одна дорожка данных и окончание диска. Формат 1: сведения о сессии.
        uint8_t format = cdb[2] & 0x0F;
        if (!format) format = cdb[9] >> 6;
        const bool leadOut = !format && cdb[6] == 0xAA;
        if (format > 1 || (!format && cdb[6] > 1 && !leadOut)) return 0;
        response[2] = response[3] = 1;
        uint32_t n = 4;
        auto track = [&](uint8_t number, uint32_t lba)
        {
            uint8_t* p = response + n;
            p[1] = 0x14;
            p[2] = number;
            if (cdb[1] & 2)
            {
                uint64_t frames = uint64_t(lba) + 150;
                p[5] = uint8_t(frames / (75 * 60));
                p[6] = uint8_t((frames / 75) % 60);
                p[7] = uint8_t(frames % 75);
            }
            else
            {
                p[4] = uint8_t(lba >> 24);
                p[5] = uint8_t(lba >> 16);
                p[6] = uint8_t(lba >> 8);
                p[7] = uint8_t(lba);
            }
            n += 8;
        };
        if (!leadOut) track(1, 0);
        if (!format) track(0xAA, sectors);
        response[1] = uint8_t(n - 2);
        return n;
    }
}
