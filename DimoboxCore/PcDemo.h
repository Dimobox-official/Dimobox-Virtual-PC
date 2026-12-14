#pragma once

#include <cstdint>
#include <string>
#include <vector>


// Демо-дискета PC-режима (1.44 МБ): загрузочный сектор читает программу через INT 13h,
// программа печатает сведения через BIOS, ждёт клавишу, затем включает защищённый режим,
// страничную память и прерывания таймера и клавиатуры и показывает их счётчики.
std::vector<uint8_t> BuildPcDemoImage();

bool CreatePcDemoFloppy(const std::string& path);

// Загрузочный CD (ISO 9660 + El Torito с эмуляцией дискеты 1.44 МБ) с той же демо-программой
std::vector<uint8_t> BuildPcDemoIso();

bool CreatePcDemoIso(const std::string& path);
