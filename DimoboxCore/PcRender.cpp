#include "PcFrontend.h"
#include "PcMachine.h"
#include "PcFont.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <cstring>

#if defined(__aarch64__) && defined(__ARM_NEON) && !defined(__AARCH64EB__)
#include <arm_neon.h>
#endif


// Рисование экрана машины (текст, VGA, VESA) в буфер ARGB — общее для Windows и Android
namespace
{
    const std::array<uint32_t, 65536>& Rgb565Palette()
    {
        static const std::array<uint32_t, 65536> palette = []
        {
            std::array<uint32_t, 65536> result{};

            for (uint32_t p = 0; p < result.size(); p++)
            {
                uint32_t r = (p >> 11) & 0x1F;
                uint32_t g = (p >> 5) & 0x3F;
                uint32_t b = p & 0x1F;

                result[p] = 0xFF000000 | ((r * 255 / 31) << 16) | ((g * 255 / 63) << 8) | (b * 255 / 31);
            }

            return result;
        }();

        return palette;
    }

    // 15 бит: X1R5G5B5 (Cirrus, скрытый регистр DAC 0xF0)
    const std::array<uint32_t, 65536>& Rgb555Palette()
    {
        static const std::array<uint32_t, 65536> palette = []
        {
            std::array<uint32_t, 65536> result{};

            for (uint32_t p = 0; p < result.size(); p++)
            {
                uint32_t r = (p >> 10) & 0x1F;
                uint32_t g = (p >> 5) & 0x1F;
                uint32_t b = p & 0x1F;

                result[p] = 0xFF000000 | ((r * 255 / 31) << 16) | ((g * 255 / 31) << 8) | (b * 255 / 31);
            }

            return result;
        }();

        return palette;
    }

    template<bool rgb565>
    void RenderRgb16Row(const uint8_t* src, uint32_t* out, int width)
    {
        int x = 0;
#if defined(__aarch64__) && defined(__ARM_NEON) && !defined(__AARCH64EB__)
        // По 8 пикселей без зависимых чтений из таблицы на 256 КиБ. Коэффициенты
        // дают точно прежнее целочисленное деление и не переполняют uint16_t.
        constexpr unsigned scale5 = 2106, scale6 = 1036, bias6 = 12;
        static_assert([] {
            for (unsigned i = 0; i < 32; ++i)
                if ((i * scale5 >> 8) != i * 255 / 31) return false;
            for (unsigned i = 0; i < 64; ++i)
                if (((i * scale6 + bias6) >> 8) != i * 255 / 63) return false;
            return 31 * scale5 <= 65535 && 63 * scale6 + bias6 <= 65535;
        }());
        static const bool neon = std::getenv("DIMOBOX_NORGB16NEON") == nullptr;
        if (neon)
        {
            const uint16x8_t mask5 = vdupq_n_u16(31);
            for (; x + 8 <= width; x += 8)
            {
                const uint16x8_t p = vreinterpretq_u16_u8(vld1q_u8(src + 2 * x));
                const uint16x8_t b = vandq_u16(p, mask5);
                const uint16x8_t g = vandq_u16(vshrq_n_u16(p, 5), vdupq_n_u16(rgb565 ? 63 : 31));
                const uint16x8_t r = rgb565 ? vshrq_n_u16(p, 11) : vandq_u16(vshrq_n_u16(p, 10), mask5);
                uint8x8x4_t bgra;
                bgra.val[0] = vshrn_n_u16(vmulq_n_u16(b, scale5), 8);
                bgra.val[1] = vshrn_n_u16(rgb565 ? vmlaq_n_u16(vdupq_n_u16(bias6), g, scale6)
                                                  : vmulq_n_u16(g, scale5), 8);
                bgra.val[2] = vshrn_n_u16(vmulq_n_u16(r, scale5), 8);
                bgra.val[3] = vdup_n_u8(0xFF);
                vst4_u8(reinterpret_cast<uint8_t*>(out + x), bgra);
            }
        }
#endif
        if (x == width) return;
        const auto& palette = rgb565 ? Rgb565Palette() : Rgb555Palette();
        for (; x < width; ++x)
        {
            uint32_t p = (uint32_t)src[x * 2] | ((uint32_t)src[x * 2 + 1] << 8);
            out[x] = palette[p];
        }
    }

    uint32_t DacColor(const PcVga& vga, int index)
    {
        const uint8_t* c = vga.dac[index & 0xFF];

        return 0xFF000000u |
            ((uint32_t)(c[0] * 255 / 63) << 16) |
            ((uint32_t)(c[1] * 255 / 63) << 8) |
            (uint32_t)(c[2] * 255 / 63);
    }


    void DrawMessage(uint32_t* pixels, int width, int row, const char* text, uint32_t color)
    {
        const uint8_t* font = PcFont(16);

        int col = (width / 8 - (int)std::strlen(text)) / 2;

        for (int i = 0; text[i]; i++)
        {
            const uint8_t* g = font + (uint8_t)text[i] * 16;

            for (int y = 0; y < 16; y++)
            {
                for (int x = 0; x < 8; x++)
                {
                    if (g[y] & (0x80 >> x))
                    {
                        pixels[(row * 16 + y) * width + (col + i) * 8 + x] = color;
                    }
                }
            }
        }
    }
}


void RenderPcScreen(
    PcMachine& machine,
    uint32_t* pixels,
    int& width,
    int& height,
    bool blinkPhase
)
{
    PcVga& vga = machine.vga;
    int mode = vga.mode;
    bool textMode = mode <= 3 || mode == 7;

    // virtio-gpu: драйвер гостя назначил кадр (SET_SCANOUT) — показываем его
    // VMware SVGA: драйвер описал экран (Screen Object) — показываем его буфер
    if (machine.vmsvga.enabled && machine.vmsvga.Displaying())
    {
        if (!textMode || machine.vmsvga.HasVisibleContent())
        {
            machine.vmsvga.Render(pixels, width, height);
            machine.vmsvga.DrawCursor(pixels, width, height);
            return;
        }
    }

    if (machine.virtioGpu.Displaying())
    {
        machine.virtioGpu.Render(pixels, width, height);
        return;
    }

    // 3dfx Voodoo включила свой выход (fbiInit0 бит 0): показываем её передний буфер вместо VGA
    // отладка: DIMOBOX_VOODOO_SHOWVGA=1 — смотреть обычный экран (сообщения Windows под картинкой Voodoo)
    static const bool showVga = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_VOODOO_SHOWVGA"); bool b = v != nullptr; std::free(v); return b; }();

    if (!showVga && machine.voodoo.enabled && machine.voodoo.Displaying())
    {
        machine.voodoo.Render(pixels, width, height);
        return;
    }

    // VESA: кадр прямо из видеопамяти
    if (vga.vbe.enabled)
    {
        // Границы строки и декодер пикселей должны использовать один и тот же bpp.
        const PcVga::Vbe vbe = vga.vbe;

        width = std::clamp(vbe.width, 1, PcMaxFrameWidth);
        height = std::clamp(vbe.height, 1, PcMaxFrameHeight);

        uint32_t palette[256];

        if (vbe.bpp == 8)
        {
            for (int i = 0; i < 256; i++)
            {
                palette[i] = DacColor(vga, i & vga.dacMask);
            }
        }

        const auto& vram = machine.vram;
        int bytes = (vbe.bpp + 7) / 8;

        for (int y = 0; y < height; y++)
        {
            size_t row = (size_t)vbe.start + (size_t)y * vbe.pitch;

            uint32_t* out = pixels + (size_t)y * width;

            if (row + (size_t)width * bytes > vram.size())
            {
                for (int x = 0; x < width; x++)
                {
                    out[x] = 0xFF000000;
                }

                continue;
            }

            const uint8_t* src = vram.data() + row;

            switch (vbe.bpp)
            {
            case 8:
                for (int x = 0; x < width; x++)
                {
                    out[x] = palette[src[x]];
                }
                break;

            case 15:
                RenderRgb16Row<false>(src, out, width);
                break;

            case 16:
                RenderRgb16Row<true>(src, out, width);
                break;

            case 24:
                for (int x = 0; x < width; x++)
                {
                    out[x] = 0xFF000000 | ((uint32_t)src[x * 3 + 2] << 16) |
                        ((uint32_t)src[x * 3 + 1] << 8) | src[x * 3];
                }
                break;

            case 32:
                // B,G,R,X и ARGB совпадают по трём цветовым байтам; оставляем
                // преобразование одним линейным проходом, не вычисляя каналы отдельно.
                for (int x = 0; x < width; x++)
                {
                    uint32_t p;
                    std::memcpy(&p, src + (size_t)x * 4, sizeof(p));
                    out[x] = p | 0xFF000000;
                }
                break;

            default:
                std::fill(out, out + width, 0xFF000000);
                break;
            }
        }

        if (machine.cirrus.enabled)
        {
            machine.cirrus.DrawCursor(pixels, width, height);
        }

        if (machine.vmsvga.enabled)
        {
            machine.vmsvga.DrawCursor(pixels, width, height);
        }

        if (machine.dgpu.enabled)
        {
            machine.dgpu.DrawCursor(pixels, width, height);
        }

        return;
    }

    bool cga = mode >= 4 && mode <= 6;

    if ((vga.gc[6] & 0x01) && !cga)
    {
        width = vga.DisplayWidth();
        height = vga.DisplayHeight();

        if (width < 160 || width > 720)
        {
            width = 640;
        }

        if (height < 100 || height > 480)
        {
            height = 480;
        }

        uint32_t start = vga.StartAddress();
        uint32_t line = vga.LineBytes();

        if (vga.attr[0x10] & 0x40)
        {
            // 256 цветов
            uint32_t palette[256];

            for (int i = 0; i < 256; i++)
            {
                palette[i] = DacColor(vga, i & vga.dacMask);
            }

            if (!vga.Planar())
            {
                // chain-4 (режим 13h): линейная память, адреса CRTC в двойных словах
                const uint8_t* vram = machine.ram + 0xA0000;

                for (int y = 0; y < height; y++)
                {
                    uint32_t row = start * 4 + (uint32_t)y * line * 4;

                    for (int x = 0; x < width; x++)
                    {
                        pixels[y * width + x] = palette[vram[(row + x) & 0xFFFF]];
                    }
                }
            }
            else
            {
                // «режим X»: точка x лежит в плоскости x & 3
                for (int y = 0; y < height; y++)
                {
                    uint32_t row = start + (uint32_t)y * line;

                    for (int x = 0; x < width; x++)
                    {
                        pixels[y * width + x] = palette[vga.planes[x & 3][(row + x / 4) & 0xFFFF]];
                    }
                }
            }

            return;
        }

        // 16 цветов: бит точки из каждой из четырёх плоскостей
        uint32_t palette[16];

        for (int i = 0; i < 16; i++)
        {
            // бит P54S: биты 5-4 индекса DAC из регистра 14h вместо регистра палитры
            palette[i] = DacColor(vga, (vga.attr[0x10] & 0x80)
                ? (vga.attr[i] & 0x0F) | ((vga.attr[0x14] & 0x0F) << 4)
                : (vga.attr[i] & 0x3F) | ((vga.attr[0x14] & 0x0C) << 4));
        }

        uint8_t enable = vga.attr[0x12] & 0x0F;

        for (int y = 0; y < height; y++)
        {
            uint32_t row = start + (uint32_t)y * line;

            for (int bx = 0; bx < width / 8; bx++)
            {
                uint32_t off = (row + bx) & 0xFFFF;

                uint8_t p0 = vga.planes[0][off];
                uint8_t p1 = vga.planes[1][off];
                uint8_t p2 = vga.planes[2][off];
                uint8_t p3 = vga.planes[3][off];

                uint32_t* out = pixels + y * width + bx * 8;

                for (int i = 0; i < 8; i++)
                {
                    int shift = 7 - i;

                    int index =
                        ((p0 >> shift) & 1) |
                        (((p1 >> shift) & 1) << 1) |
                        (((p2 >> shift) & 1) << 2) |
                        (((p3 >> shift) & 1) << 3);

                    out[i] = palette[index & enable];
                }
            }
        }

        return;
    }

    if (mode > 7 || cga)
    {
        width = 640;
        height = 400;

        for (int i = 0; i < width * height; i++)
        {
            pixels[i] = 0xFF000000;
        }

        char text[80];

        std::snprintf(text, sizeof(text), "Video mode %02Xh is not supported yet", mode);

        DrawMessage(pixels, width, 11, text, 0xFFFFFF55);
        DrawMessage(pixels, width, 13, "(text, 16-color and 256-color VGA modes work)", 0xFFAAAAAA);

        return;
    }

    // ОС в защищённом режиме меняет CRTC напрямую, не обновляя параметры BIOS.
    // Например, русский установщик XP включает 80x33 со шрифтом 8x12.
    int columns = vga.crtc[0x01] + 1;
    int charHeight = (vga.crtc[0x09] & 0x1F) + 1;
    int scanLines = vga.DisplayHeight();

    if (vga.crtc[0x09] & 0x80)
    {
        scanLines /= 2;
    }

    int rows = scanLines / charHeight;

    if (columns <= 0 || columns > 132)
    {
        columns = 80;
    }

    if (rows <= 0 || rows > 60)
    {
        rows = 25;
    }

    if (charHeight < 1 || charHeight > 32)
    {
        charHeight = 16;
    }

    if (rows * charHeight > 768)
    {
        rows = 768 / charHeight;
    }

    width = columns * 8;
    height = rows * charHeight;

    // символы — из знакогенератора (плоскость 2, 32 байта на символ): гость может загрузить свой шрифт
    // (кириллица в установке Windows XP, display.sys DOS)
    const uint8_t* fontA = vga.planes[2] + vga.FontBase();
    const uint8_t* fontB = vga.planes[2] + vga.FontBase(false);

    uint32_t base = mode == 7 ? 0xB0000 : 0xB8000;
    uint32_t start = vga.StartAddress();

    uint32_t palette[16];

    for (int i = 0; i < 16; i++)
    {
        palette[i] = DacColor(vga, vga.attr[i] & 0x3F);
    }

    bool blinkEnabled = vga.BlinkEnabled();

    uint32_t cursor = vga.CursorAddress() - start;

    int cursorStart = vga.crtc[0x0A] & 0x1F;
    int cursorEnd = vga.crtc[0x0B] & 0x1F;

    if (cursorStart >= charHeight)
    {
        cursorStart = charHeight - 2;
    }

    if (cursorEnd >= charHeight)
    {
        cursorEnd = charHeight - 1;
    }

    bool showCursor = vga.CursorVisible() && blinkPhase;

    for (int row = 0; row < rows; row++)
    {
        for (int col = 0; col < columns; col++)
        {
            uint32_t cell = (uint32_t)(row * columns + col);
            uint32_t a = base + (((start + cell) * 2) & 0x7FFF);

            uint8_t glyph = machine.ram[a];
            uint8_t attr = machine.ram[a + 1];

            int bgIndex = attr >> 4;

            uint32_t fg = palette[attr & 0x0F];

            if (blinkEnabled)
            {
                bgIndex &= 7;

                if ((attr & 0x80) && !blinkPhase)
                {
                    fg = palette[bgIndex];
                }
            }

            uint32_t bg = palette[bgIndex];

            const uint8_t* g = ((attr & 8) ? fontA : fontB) + glyph * 32;

            for (int y = 0; y < charHeight; y++)
            {
                uint32_t* line = pixels + (row * charHeight + y) * width + col * 8;

                uint8_t bits = g[y];

                if (showCursor && cell == cursor && y >= cursorStart && y <= cursorEnd)
                {
                    bits = 0xFF;
                }

                for (int x = 0; x < 8; x++)
                {
                    line[x] = (bits & (0x80 >> x)) ? fg : bg;
                }
            }
        }
    }

    // Setup BIOS: указатель мыши — пиксельная стрелка «Windows Black» (XP): чёрная заливка, белый контур в точку
    int pointerX, pointerY;

    if (machine.bios.SetupPointer(pointerX, pointerY))
    {
        static const char* const arrow[19] =
        {
            "1           ",
            "11          ",
            "121         ",
            "1221        ",
            "12221       ",
            "122221      ",
            "1222221     ",
            "12222221    ",
            "122222221   ",
            "1222222221  ",
            "12222222221 ",
            "122222111111",
            "1221221     ",
            "121 1221    ",
            "11  1221    ",
            "1    1221   ",
            "     1221   ",
            "      1221  ",
            "       11   ",
        };

        // координаты мыши — в точках 640x400, экран может быть другим (25/43/50 строк)
        int px0 = pointerX * width / 640;
        int py0 = pointerY * height / 400;

        for (int row = 0; row < 19; row++)
        {
            for (int col = 0; col < 12; col++)
            {
                char p = arrow[row][col];
                int px = px0 + col;
                int py = py0 + row;

                if (p == ' ' || px >= width || py >= height)
                {
                    continue;
                }

                pixels[(size_t)py * width + px] = p == '1' ? 0xFFFFFFFF : 0xFF000000;
            }
        }
    }
}
