#pragma once


// Тесты PC-режима (процессор x86, BIOS, устройства). Запуск: DimoboxCore.exe --test-pc
int RunPcTests();

// Аппаратный тест MMIO x64 через WHPX; 77 — гипервизор недоступен.
int RunHyperMmioTests();

// Сравнение кэша DDI на одинаковых случайных чтениях по 4 КиБ.
int RunDdiCacheBenchmark();

// Скорость процессора PC-режима (миллионы инструкций в секунду): --bench-pc
int RunPcBenchmark();

// снимок файлового менеджера Dimobox Core в BMP: --pc-gui-shot <файл>
#include <string>
// scene: "" — File Manager, "apps" — с окнами приложений, "logo" — заставка, "setup" — BIOS Setup
int SavePcGuiShot(const std::string& path, const std::string& scene = "");

// машина без окна (отладка): снимки экрана, состояние VGA/мыши и журнал в папку dir, клавиши из dir\keys.txt
struct PcConfig;
int RunPcHeadless(const PcConfig& config, const std::string& dir);
