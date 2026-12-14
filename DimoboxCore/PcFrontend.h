#pragma once

#include <cstdint>
#include <string>


class SDLWindow;
class PcMachine;
struct PcConfig;


// Окно PC-режима: поток машины, вывод экрана VGA, клавиатура (скан-коды), динамик.
// Возвращает код выхода программы.
int RunPcMachine(
    SDLWindow& screen,
    const PcConfig& config,
    const std::string& title
);


// наибольший кадр (режимы VESA до 3840x2160): буфер для RenderPcScreen — не меньше PcMaxFrameWidth * PcMaxFrameHeight
const int PcMaxFrameWidth = 3840;
const int PcMaxFrameHeight = 2160;

// Рисует текущий экран машины в буфер ARGB (размером см. выше). width/height — размер получившегося кадра.
void RenderPcScreen(
    PcMachine& machine,
    uint32_t* pixels,
    int& width,
    int& height,
    bool blinkPhase
);
