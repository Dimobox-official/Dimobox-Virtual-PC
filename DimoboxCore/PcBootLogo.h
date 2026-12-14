#pragma once

#include <cstdint>
#include <string>
#include <vector>


class PcMachine;


// Графическая заставка загрузки (VESA 640x480x32). Рисует в видеопамять машины.
namespace PcBootLogo
{

    const int Width = 640;
    const int Height = 480;

    const int BarX = 170;
    const int BarY = 386;
    const int BarWidth = 300;
    const int BarHeight = 8;

    // фон, логотип (или картинка BMP по пути imagePath), подсказки клавиш
    void Draw(PcMachine& m, const std::string& imagePath);

    // полоса загрузки: fraction от 0 до 1
    void Progress(PcMachine& m, double fraction);

    // обои рабочего стола Dimobox GUI: градиент, свечение, куб и надпись
    void Wallpaper(uint32_t* fb, int width, int height);

    // --bake-fonts: маски текста заставки (Segoe UI через GDI) для сборок без Windows; пусто не на Windows
    std::vector<uint8_t> ExportTexts();

}
