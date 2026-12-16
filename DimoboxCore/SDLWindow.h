#pragma once

#include <SDL2/SDL.h>
#include <string>
#include <deque>
#include <functional>
#include <cstdint>

#include "Input.h"


// Низкоуровневое SDL-окно: пиксельный шрифт 8x8, прямоугольники, события.
// Ничего не знает ни про VGA, ни про Shell.

class SDLWindow
{

public:

    // логические размеры экрана (масштабируются целым числом пикселей)
    static const int LogicalWidth = 656;
    static const int LogicalHeight = 316;

    static const int GlyphSize = 8;


    bool Init();

    void Clear();

    void Present();

    bool ProcessEvents();

    // следующая клавиша из очереди ввода, KeyCode::None если пусто
    KeyEvent GetKey();

    void SetColor(
        Uint8 r,
        Uint8 g,
        Uint8 b
    );

    void FillRect(
        int x,
        int y,
        int w,
        int h
    );

    void DrawGlyph(
        char c,
        int x,
        int y
    );

    void DrawText(
        std::string text,
        int x,
        int y
    );

    // заголовок окна (UTF-8); у ВМ — её имя
    void SetTitle(
        const std::string& title
    );

    void Shutdown();


    // ---- PC-режим: клавиши как скан-коды и вывод готового кадра ----

    struct RawKey
    {
        SDL_Scancode scancode;
        bool down;
        bool ctrl;
        bool alt;
    };

    // true — ProcessEvents складывает нажатия и отпускания в очередь скан-кодов
    void SetRawKeyboard(bool on);

    bool PopRawKey(RawKey& key);

    // кадр ARGB8888 width x height, растягивается на окно 4:3
    void PresentPixels(
        const uint32_t* pixels,
        int width,
        int height
    );

    // мышь гостя: накопленное смещение с прошлого вызова; false — мышь не захвачена
    struct MouseState
    {
        int dx = 0;
        int dy = 0;
        int wheel = 0;
        uint8_t buttons = 0;
        bool changed = false;
    };

    bool TakeMouse(MouseState& out);

    void CaptureMouse(bool on);

    bool MouseCaptured() const { return mouseCaptured; }

    // окно 4:3 по размеру экрана (для PC-режима)
    void FitWindow43();

    // ---- строка управления поверх кадра (PC-режим) ----

    // логическая область кадра (в этих же координатах приходят события мыши)
    int ViewWidth() const { return viewWidth; }
    int ViewHeight() const { return viewHeight; }

    // указатель, пока мышь не захвачена; false — указатель вне окна
    bool Pointer(int& x, int& y) const { x = pointerX; y = pointerY; return pointerInside && !mouseCaptured; }

    // щелчок без захвата мыши: true — щелчок забрала строка управления (мышь не захватывается)
    std::function<bool(int x, int y, int button)> onUiClick;

    // слой внизу кадра: ширина = ViewWidth, высота h (0 — нет); ARGB с прозрачностью
    void SetOverlay(const uint32_t* pixels, int w, int h);

    // слой в пикселях окна (чёткий при любом масштабе): у нижнего края, выдвинут на shown точек, alpha — прозрачность
    void SetOverlayHd(const uint32_t* pixels, int w, int h, int shown, uint8_t alpha);

    // строки CRT поверх кадра: каждая вторая строка вывода затемнена (эффект старого монитора)
    void SetCrtLines(bool on);

    // размер окна в точках вывода и указатель в них же (false — указатель вне окна или мышь захвачена)
    void OutputSize(int& w, int& h) const;

    bool WindowPointer(int& x, int& y) const;

    // окно Windows (для меню и диалогов)
    void* NativeHandle();

    void ToggleFullscreen();

    bool IsFullscreen() const;

    // закреплённая панель внизу (как строка состояния VMware): кадр гостя рисуется над ней, окно выше на h точек
    void SetDock(int h) { dock = h; }

    // пользователь изменил размер окна (потянул, развернул, на весь экран): новый размер области кадра.
    // Смену размера самой программой (окно под пропорции кадра) не сообщает
    bool TakeResize(int& w, int& h);


    // обратно текстовый экран DimoboxOS после кадров PresentPixels (графическая оболочка)
    void ResetView();


private:

    bool userResized = false;
    int programW = 0;
    int programH = 0;

    SDL_Window* window = nullptr;
    SDL_Renderer* renderer = nullptr;
    SDL_Texture* atlas = nullptr;

    SDL_Texture* frame = nullptr;
    int frameWidth = 0;
    int frameHeight = 0;

    bool rawKeyboard = false;
    std::deque<RawKey> rawKeys;

    bool mouseCaptured = false;
    MouseState mouse;

    int viewWidth = 640;
    int viewHeight = 480;
    int pointerX = -1;
    int pointerY = -1;
    bool pointerInside = false;

    SDL_Texture* overlay = nullptr;
    int overlayWidth = 0;
    int overlayHeight = 0;
    int overlayShown = 0;
    bool overlayHd = false;
    int dock = 0;
    int overlayHdShown = 0;
    uint8_t overlayAlpha = 255;

    bool crtLines = false;
    SDL_Texture* scanlines = nullptr;
    int scanlinesHeight = 0;

    Uint8 colorR = 0;
    Uint8 colorG = 255;
    Uint8 colorB = 70;

    std::deque<KeyEvent> keys;

    void PushKey(KeyEvent key);

    void PushCharacter(char c);

};
