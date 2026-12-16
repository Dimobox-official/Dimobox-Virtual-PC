#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <vector>


// Панель управления машиной у нижнего края окна (как строка состояния VirtualBox): носители, общая папка, сеть,
// звук, пауза, сброс, Ctrl+Alt+Del, кнопка питания, снимки, скриншот, полный экран. Рисуется GDI+ в точках окна
// (сглаженный текст и векторные значки), выезжает и подсвечивает кнопки плавно.
class PcControlBar
{

public:

    enum Id { None, Hdd, Cd, Floppy, Shared, Net, Sound, Pause, Reset, CtrlAltDel, Power, Snapshot, Shot, Full, Crt };

    struct Item
    {
        Id id;
        std::wstring label;     // подпись рядом со значком (пусто — только значок)
        std::wstring tip;       // подсказка справа при наведении
        bool enabled = true;    // носитель вставлен, звук и сеть включены
        bool busy = false;      // индикатор активности (диск читается или пишется)
        bool group = false;     // перед кнопкой — разделитель
    };

    static const int Height = 48;

    PcControlBar();

    ~PcControlBar();

    // анимация: показать или спрятать; true — панель хоть немного видна
    bool Animate(bool show);

    // кадр панели шириной width (точки окна); px, py — указатель в точках окна (или -1)
    void Render(int width, int outHeight, const std::vector<Item>& items, const std::wstring& status, int px, int py);

    const uint32_t* Pixels() const { return pixels.data(); }

    int Width() const { return width; }

    // сколько точек панели видно и её прозрачность
    int Shown() const;

    uint8_t Alpha() const;

    // кнопка под указателем (координаты окна)
    Id Hit(int x, int y) const;

    // середина кнопки над панелью — сюда открывается меню
    bool Anchor(Id id, int& x, int& y) const;


private:

    struct Rect
    {
        Id id;
        int x0, y0, x1, y1;
    };

    std::vector<uint32_t> pixels;
    std::vector<Rect> rects;
    std::map<int, double> hover;    // плавная подсветка
    int width = 0;
    int outHeight = 0;
    double shown = 0.0;             // 0..1
    double lastMs = 0.0;
    uintptr_t gdiplus = 0;
};

// --bar-shot <файл.bmp>: снимок панели для проверки внешнего вида
int SaveControlBarShot(const char* path);
