#include "PcFont.h"
#include "Font8x8.h"

#include <cstring>


namespace
{

    // символы 0x01..0x1F и 0x7F (8x8, младший бит — левая точка, как в Font8x8.h)
    const uint8_t Control8x8[32][8] =
    {
        { 0, 0, 0, 0, 0, 0, 0, 0 },
        { 0x7E, 0x81, 0xA5, 0x81, 0xBD, 0x99, 0x81, 0x7E },    // ☺
        { 0x7E, 0xFF, 0xDB, 0xFF, 0xC3, 0xE7, 0xFF, 0x7E },    // ☻
        { 0x36, 0x7F, 0x7F, 0x7F, 0x3E, 0x1C, 0x08, 0x00 },    // ♥
        { 0x08, 0x1C, 0x3E, 0x7F, 0x3E, 0x1C, 0x08, 0x00 },    // ♦
        { 0x1C, 0x3E, 0x1C, 0x7F, 0x7F, 0x6B, 0x08, 0x1C },    // ♣
        { 0x08, 0x08, 0x1C, 0x3E, 0x7F, 0x3E, 0x08, 0x1C },    // ♠
        { 0x00, 0x00, 0x18, 0x3C, 0x3C, 0x18, 0x00, 0x00 },    // •
        { 0xFF, 0xFF, 0xE7, 0xC3, 0xC3, 0xE7, 0xFF, 0xFF },    // ◘
        { 0x00, 0x3C, 0x66, 0x42, 0x42, 0x66, 0x3C, 0x00 },    // ○
        { 0xFF, 0xC3, 0x99, 0xBD, 0xBD, 0x99, 0xC3, 0xFF },    // ◙
        { 0xF0, 0xE0, 0xF0, 0xBE, 0x33, 0x33, 0x33, 0x1E },    // ♂
        { 0x3C, 0x66, 0x66, 0x66, 0x3C, 0x18, 0x7E, 0x18 },    // ♀
        { 0xFC, 0xCC, 0xFC, 0x0C, 0x0C, 0x0E, 0x0F, 0x07 },    // ♪
        { 0xFE, 0xC6, 0xFE, 0xC6, 0xC6, 0xE6, 0x67, 0x03 },    // ♫
        { 0x99, 0x5A, 0x3C, 0xE7, 0xE7, 0x3C, 0x5A, 0x99 },    // ☼
        { 0x01, 0x07, 0x1F, 0x7F, 0x1F, 0x07, 0x01, 0x00 },    // ►
        { 0x40, 0x70, 0x7C, 0x7F, 0x7C, 0x70, 0x40, 0x00 },    // ◄
        { 0x18, 0x3C, 0x7E, 0x18, 0x18, 0x7E, 0x3C, 0x18 },    // ↕
        { 0x66, 0x66, 0x66, 0x66, 0x66, 0x00, 0x66, 0x00 },    // ‼
        { 0xFE, 0xDB, 0xDB, 0xDE, 0xD8, 0xD8, 0xD8, 0x00 },    // ¶
        { 0x7C, 0xC6, 0x1C, 0x36, 0x36, 0x1C, 0x33, 0x1E },    // §
        { 0x00, 0x00, 0x00, 0x00, 0x7E, 0x7E, 0x7E, 0x00 },    // ▬
        { 0x18, 0x3C, 0x7E, 0x18, 0x7E, 0x3C, 0x18, 0xFF },    // ↨
        { 0x18, 0x3C, 0x7E, 0x18, 0x18, 0x18, 0x18, 0x00 },    // ↑
        { 0x18, 0x18, 0x18, 0x18, 0x7E, 0x3C, 0x18, 0x00 },    // ↓
        { 0x00, 0x18, 0x30, 0x7F, 0x30, 0x18, 0x00, 0x00 },    // →
        { 0x00, 0x0C, 0x06, 0x7F, 0x06, 0x0C, 0x00, 0x00 },    // ←
        { 0x00, 0x00, 0x03, 0x03, 0x03, 0x7F, 0x00, 0x00 },    // ∟
        { 0x00, 0x24, 0x66, 0xFF, 0x66, 0x24, 0x00, 0x00 },    // ↔
        { 0x00, 0x18, 0x3C, 0x7E, 0xFF, 0xFF, 0x00, 0x00 },    // ▲
        { 0x00, 0xFF, 0xFF, 0x7E, 0x3C, 0x18, 0x00, 0x00 },    // ▼
    };

    const uint8_t House8x8[8] = { 0x08, 0x1C, 0x36, 0x63, 0x63, 0x63, 0x7F, 0x00 };


    // 0x80..0xAF: базовая буква и знак над ней (0 — нет, 1 — две точки, 2 — штрих, 3 — кружок, 4 — тильда, 5 — крышка)
    struct Accented
    {
        char base;
        uint8_t mark;
    };

    const Accented Latin[48] =
    {
        { 'C', 0 }, { 'u', 1 }, { 'e', 2 }, { 'a', 5 }, { 'a', 1 }, { 'a', 2 }, { 'a', 3 }, { 'c', 0 },
        { 'e', 5 }, { 'e', 1 }, { 'e', 2 }, { 'i', 1 }, { 'i', 5 }, { 'i', 2 }, { 'A', 1 }, { 'A', 3 },
        { 'E', 2 }, { 'a', 0 }, { 'A', 0 }, { 'o', 5 }, { 'o', 1 }, { 'o', 2 }, { 'u', 5 }, { 'u', 2 },
        { 'y', 1 }, { 'O', 1 }, { 'U', 1 }, { 'c', 0 }, { 'L', 0 }, { 'Y', 0 }, { 'P', 0 }, { 'f', 0 },
        { 'a', 2 }, { 'i', 2 }, { 'o', 2 }, { 'u', 2 }, { 'n', 4 }, { 'N', 4 }, { 'a', 0 }, { 'o', 0 },
        { '?', 0 }, { '-', 0 }, { '-', 0 }, { '%', 0 }, { '%', 0 }, { '!', 0 }, { '<', 0 }, { '>', 0 },
    };

    // 0xE0..0xFF: похожие символы ASCII
    const char Greek[32] =
    {
        'a', 'B', 'r', 'n', 'E', 'o', 'u', 't', 'O', 'O', 'O', 'd', '8', 'o', 'e', 'n',
        '=', '+', '>', '<', '|', '|', '/', '~', 'o', '.', '.', 'v', 'n', '2', 0, ' '
    };


    // линии рамок для 0xB3..0xDA: вверх, вниз, влево, вправо (0 — нет, 1 — одинарная, 2 — двойная)
    const uint8_t Box[40][4] =
    {
        { 1, 1, 0, 0 }, { 1, 1, 1, 0 }, { 1, 1, 2, 0 }, { 2, 2, 1, 0 }, { 0, 2, 1, 0 },
        { 0, 1, 2, 0 }, { 2, 2, 2, 0 }, { 2, 2, 0, 0 }, { 0, 2, 2, 0 }, { 2, 0, 2, 0 },
        { 2, 0, 1, 0 }, { 1, 0, 2, 0 }, { 0, 1, 1, 0 }, { 1, 0, 0, 1 }, { 1, 0, 1, 1 },
        { 0, 1, 1, 1 }, { 1, 1, 0, 1 }, { 0, 0, 1, 1 }, { 1, 1, 1, 1 }, { 1, 1, 0, 2 },
        { 2, 2, 0, 1 }, { 2, 0, 0, 2 }, { 0, 2, 0, 2 }, { 2, 0, 2, 2 }, { 0, 2, 2, 2 },
        { 2, 2, 0, 2 }, { 0, 0, 2, 2 }, { 2, 2, 2, 2 }, { 1, 0, 2, 2 }, { 2, 0, 1, 1 },
        { 0, 1, 2, 2 }, { 0, 2, 1, 1 }, { 2, 0, 0, 1 }, { 1, 0, 0, 2 }, { 0, 1, 0, 2 },
        { 0, 2, 0, 1 }, { 2, 2, 1, 1 }, { 1, 1, 2, 2 }, { 1, 0, 1, 0 }, { 0, 1, 0, 1 },
    };


    uint8_t Fonts[3][256 * 16];

    bool built = false;


    // из шрифта 8x8 (младший бит слева) в строку VGA (старший бит слева)
    uint8_t Mirror(uint8_t v)
    {
        uint8_t out = 0;

        for (int i = 0; i < 8; i++)
        {
            if (v & (1 << i))
            {
                out |= (uint8_t)(0x80 >> i);
            }
        }

        return out;
    }


    void Glyph8x8(int code, uint8_t out[8])
    {
        std::memset(out, 0, 8);

        if (code >= 0x20 && code < 0x7F)
        {
            for (int i = 0; i < 8; i++)
            {
                out[i] = Mirror(kFont8x8[code - 0x20][i]);
            }

            return;
        }

        if (code > 0 && code < 0x20)
        {
            for (int i = 0; i < 8; i++)
            {
                out[i] = Mirror(Control8x8[code][i]);
            }

            return;
        }

        if (code == 0x7F)
        {
            for (int i = 0; i < 8; i++)
            {
                out[i] = Mirror(House8x8[i]);
            }

            return;
        }

        if (code >= 0x80 && code < 0xB0)
        {
            const Accented& a = Latin[code - 0x80];

            Glyph8x8(a.base, out);

            switch (a.mark)
            {
            case 1: out[0] = 0x24; break;
            case 2: out[0] = 0x08; break;
            case 3: out[0] = 0x10; break;
            case 4: out[0] = 0x32; break;
            case 5: out[0] = 0x18; break;
            default: break;
            }

            // седиль у Ç и ç
            if (code == 0x80 || code == 0x87)
            {
                out[7] = 0x10;
            }

            return;
        }

        if (code >= 0xE0)
        {
            char c = Greek[code - 0xE0];

            if (code == 0xFE)
            {
                const uint8_t square[8] = { 0, 0, 0x3C, 0x3C, 0x3C, 0x3C, 0, 0 };

                std::memcpy(out, square, 8);
                return;
            }

            if (c > ' ')
            {
                Glyph8x8(c, out);
            }
        }
    }


    void Build(uint8_t* font, int height)
    {
        std::memset(font, 0, 256 * 16);

        for (int code = 0; code < 256; code++)
        {
            uint8_t* g = font + code * height;

            if (code >= 0xB3 && code <= 0xDA)
            {
                const uint8_t* b = Box[code - 0xB3];

                int mid = height / 2 - 1;
                int top = height / 2 - 2;
                int bottom = height / 2 + 1;

                auto hline = [&](int y, int x0, int x1)
                {
                    for (int x = x0; x <= x1; x++)
                    {
                        g[y] |= (uint8_t)(0x80 >> x);
                    }
                };

                auto vline = [&](int x, int y0, int y1)
                {
                    for (int y = y0; y <= y1; y++)
                    {
                        g[y] |= (uint8_t)(0x80 >> x);
                    }
                };

                bool anyDoubleH = b[2] == 2 || b[3] == 2;
                bool anyDoubleV = b[0] == 2 || b[1] == 2;

                int vEnd = anyDoubleH ? bottom : mid;
                int vStart = anyDoubleH ? top : mid;
                int hEnd = anyDoubleV ? 5 : 3;
                int hStart = anyDoubleV ? 2 : 3;

                // вверх и вниз
                for (int dir = 0; dir < 2; dir++)
                {
                    int kind = b[dir];

                    if (!kind)
                    {
                        continue;
                    }

                    int y0 = dir == 0 ? 0 : vStart;
                    int y1 = dir == 0 ? vEnd : height - 1;

                    if (kind == 1)
                    {
                        vline(3, y0, y1);
                    }
                    else
                    {
                        vline(2, y0, y1);
                        vline(5, y0, y1);
                    }
                }

                // влево и вправо
                for (int dir = 2; dir < 4; dir++)
                {
                    int kind = b[dir];

                    if (!kind)
                    {
                        continue;
                    }

                    int x0 = dir == 2 ? 0 : hStart;
                    int x1 = dir == 2 ? hEnd : 7;

                    if (kind == 1)
                    {
                        hline(mid, x0, x1);
                    }
                    else
                    {
                        hline(top, x0, x1);
                        hline(bottom, x0, x1);
                    }
                }

                continue;
            }

            if (code >= 0xB0 && code <= 0xB2)
            {
                for (int y = 0; y < height; y++)
                {
                    uint8_t row = 0;

                    for (int x = 0; x < 8; x++)
                    {
                        bool on;

                        if (code == 0xB0)
                        {
                            on = (x % 4 == 0 && y % 2 == 0) || (x % 4 == 2 && y % 2 == 1);
                        }
                        else if (code == 0xB1)
                        {
                            on = ((x + y) & 1) == 0;
                        }
                        else
                        {
                            on = !((x % 4 == 0 && y % 2 == 0) || (x % 4 == 2 && y % 2 == 1));
                        }

                        if (on)
                        {
                            row |= (uint8_t)(0x80 >> x);
                        }
                    }

                    g[y] = row;
                }

                continue;
            }

            if (code >= 0xDB && code <= 0xDF)
            {
                for (int y = 0; y < height; y++)
                {
                    switch (code)
                    {
                    case 0xDB: g[y] = 0xFF; break;
                    case 0xDC: g[y] = y >= height / 2 ? 0xFF : 0; break;
                    case 0xDD: g[y] = 0xF0; break;
                    case 0xDE: g[y] = 0x0F; break;
                    default: g[y] = y < height / 2 ? 0xFF : 0; break;
                    }
                }

                continue;
            }

            uint8_t small[8];

            Glyph8x8(code, small);

            for (int y = 0; y < height; y++)
            {
                g[y] = small[y * 8 / height];
            }
        }
    }

}



const uint8_t* PcFont(int height)
{
    if (!built)
    {
        Build(Fonts[0], 8);
        Build(Fonts[1], 14);
        Build(Fonts[2], 16);

        built = true;
    }

    switch (height)
    {
    case 8:
        return Fonts[0];
    case 14:
        return Fonts[1];
    default:
        return Fonts[2];
    }
}
