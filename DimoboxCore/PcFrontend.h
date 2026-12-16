#pragma once

#include <cstdint>
#include <string>
#include "PcVideoLimits.h"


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


// Windows: при падении записать код, адрес и стек в файл path (машина без окна, --pc-headless)
void InstallCrashReport(const std::wstring& path);


// Буфер RenderPcScreen вмещает PcMaxFrameWidth * PcMaxFrameHeight пикселей.


// Рисует текущий экран машины в буфер ARGB (размером см. выше). width/height — размер получившегося кадра.
void RenderPcScreen(
    PcMachine& machine,
    uint32_t* pixels,
    int& width,
    int& height,
    bool blinkPhase
);
