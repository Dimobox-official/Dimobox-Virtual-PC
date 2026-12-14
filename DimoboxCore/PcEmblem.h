#pragma once

#include <cstdint>
#include <string>


// Эмблема Dimobox: изометрический куб из четырёх светящихся стеклянных панелей
// (верх — красная и зелёная половины, слева — синяя, справа — жёлтая) с неоновым свечением.
// Рисуется кодом — одна и та же в заставке BIOS, на рабочем столе, в иконках Windows и Android.
namespace PcEmblem
{
    // тёмный фон с мягким светом (как у заставки), во весь буфер
    void Background(uint32_t* fb, int width, int height, double glowX, double glowY);

    // куб с центром (cx, cy), «радиус» s (от центра до верхней вершины); поверх того, что уже в буфере
    // opaque: буфер экрана (альфа не учитывается); false — PNG с прозрачностью
    void Draw(uint32_t* fb, int width, int height, double cx, double cy, double s, bool opaque = true);

    // dimobox.ico (16..256) и PNG для Android (mipmap-*/ic_launcher_fg.png) в папку dir
    bool WriteIcons(const std::string& dir);

    // PNG 32 бит (ARGB) без сжатия
    bool WritePng(const std::string& path, const uint32_t* argb, int width, int height);
}
