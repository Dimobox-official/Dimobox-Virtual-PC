#pragma once

#include <atomic>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <vector>


class Bus;
class SDLWindow;


// Графическая оболочка в DimoboxOS (команда gui): тот же рабочий стол, что у Dimobox Core —
// файлы, Блокнот, Сапёр, Консоль, Музыка, Калькулятор, System — но на диске DimoFS, с командами
// DIMO> и в зелёных цветах DimoboxOS.
//
// Оболочка работает в потоке процессора (вместо командной строки), окно — в главном потоке.
// Между ними — DimoGuiLink: готовый кадр, клавиши и мышь.
struct DimoGuiLink
{
    std::mutex lock;

    // оболочка открыта
    std::atomic<bool> active{ false };

    // окно закрывается: оболочка должна выйти
    std::atomic<bool> quit{ false };

    // кадр (0x00RRGGBB), уже в зелёных цветах; serial растёт с каждым новым кадром
    std::vector<uint32_t> frame;
    int width = 0;
    int height = 0;
    uint64_t serial = 0;

    // клавиши как у INT 16h (скан-код << 8 | ASCII)
    std::deque<uint16_t> keys;

    // мышь: очередь состояний (указатель в точках кадра, кнопки 1 — левая, 2 — правая),
    // чтобы быстрый щелчок между двумя кадрами не потерялся
    struct Mouse
    {
        int x;
        int y;
        uint8_t buttons;
    };

    std::deque<Mouse> mouse;
    Mouse lastMouse{ -1, -1, 0 };

    // кнопки, нажатые с прошлого прохода (щелчок мог уже закончиться)
    uint8_t clicked = 0;

    // только для главного потока: окно сейчас показывает оболочку
    bool shown = false;
    uint64_t shownSerial = 0;
    std::vector<uint32_t> shownFrame;
    int shownWidth = 0;
    int shownHeight = 0;
    uint64_t shownTicks = 0;
};


// поток процессора: рабочий стол до выхода (меню «Пуск» -> Exit to DIMO>, или закрытие окна)
void RunDimoGui(Bus& bus);

// главный поток, каждый проход цикла окна: true — оболочка открыта (ввод и кадр обработаны здесь)
bool PumpDimoGui(SDLWindow& screen, DimoGuiLink& link);

// рабочий стол DimoboxOS с образом диска dmb и окном консоли (help) — в BMP, без окна (для проверки); 0 — получилось
int SaveDimoGuiShot(const std::string& dmb, const std::string& bmp);

// для тестов: команда в окне консоли оболочки -> строки консоли; files — файлы диска C: оболочки
std::vector<std::string> DimoGuiConsole(Bus& bus, const std::string& command, std::vector<std::string>* files = nullptr);
