#include <algorithm>
#include "SDLWindow.h"
#include "Font8x8.h"
#include <SDL2/SDL_syswm.h>

// windows.h из SDL_syswm.h превращает DrawText в DrawTextW
#undef DrawText

#include <cstdlib>
#include <iostream>
#include <vector>


static const int FirstGlyph = 32;
static const int GlyphCount = 95;
static const size_t MaxQueuedKeys = 256;


bool SDLWindow::Init()
{

    // Просим SDL создать окно с HiDPI framebuffer, если это поддерживает дисплей.
    SDL_SetHint(SDL_HINT_VIDEO_HIGHDPI_DISABLED, "0");

    // значок окна — иконка из ресурсов exe (1)
    SDL_SetHint(SDL_HINT_WINDOWS_INTRESOURCE_ICON, "1");
    SDL_SetHint(SDL_HINT_WINDOWS_INTRESOURCE_ICON_SMALL, "1");

    // полный захват: пока мышь захвачена, Win, Alt+Tab, Ctrl+Esc и т. п. идут гостю, а не в Windows
    // (SDL ставит низкоуровневый перехватчик клавиатуры только на время захвата)
    SDL_SetHint(SDL_HINT_GRAB_KEYBOARD, "1");
    SDL_SetHint(SDL_HINT_ALLOW_ALT_TAB_WHILE_GRABBED, "0");

    if (SDL_Init(SDL_INIT_VIDEO) != 0)
    {
        std::cout
            << "SDL init failed: "
            << SDL_GetError()
            << "\n";

        return false;
    }


    // без сглаживания — чёткие пиксели
    SDL_SetHint(
        SDL_HINT_RENDER_SCALE_QUALITY,
        "0"
    );


    window = SDL_CreateWindow(
        "DimoboxOS",
        SDL_WINDOWPOS_CENTERED,
        SDL_WINDOWPOS_CENTERED,
        LogicalWidth * 2,
        LogicalHeight * 2,
        SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI
    );


    if (!window)
    {
        std::cout
            << "SDL window failed: "
            << SDL_GetError()
            << "\n";

        return false;
    }


    renderer = SDL_CreateRenderer(
        window,
        -1,
        SDL_RENDERER_ACCELERATED
    );


    if (!renderer)
    {
        renderer = SDL_CreateRenderer(
            window,
            -1,
            SDL_RENDERER_SOFTWARE
        );
    }


    if (!renderer)
    {
        std::cout
            << "SDL renderer failed: "
            << SDL_GetError()
            << "\n";

        return false;
    }


    SDL_RenderSetLogicalSize(
        renderer,
        LogicalWidth,
        LogicalHeight
    );

    SDL_RenderSetIntegerScale(
        renderer,
        SDL_TRUE
    );


    // атлас шрифта: белые пиксели на прозрачном фоне

    SDL_Surface* surface =
        SDL_CreateRGBSurfaceWithFormat(
            0,
            GlyphCount * GlyphSize,
            GlyphSize,
            32,
            SDL_PIXELFORMAT_RGBA32
        );


    if (!surface)
    {
        return false;
    }


    Uint32 on =
        SDL_MapRGBA(surface->format, 255, 255, 255, 255);

    Uint32 off =
        SDL_MapRGBA(surface->format, 0, 0, 0, 0);


    for (int g = 0; g < GlyphCount; g++)
    {
        for (int row = 0; row < GlyphSize; row++)
        {
            Uint32* line = (Uint32*)(
                (Uint8*)surface->pixels +
                row * surface->pitch
                );

            for (int col = 0; col < GlyphSize; col++)
            {
                bool set =
                    (kFont8x8[g][row] >> col) & 1;

                line[g * GlyphSize + col] =
                    set ? on : off;
            }
        }
    }


    atlas = SDL_CreateTextureFromSurface(
        renderer,
        surface
    );

    SDL_FreeSurface(surface);


    if (!atlas)
    {
        return false;
    }


    SDL_SetTextureBlendMode(
        atlas,
        SDL_BLENDMODE_BLEND
    );


    SDL_StartTextInput();


    return true;
}



void SDLWindow::Clear()
{

    SDL_SetRenderDrawColor(
        renderer,
        0,
        10,
        0,
        255
    );


    SDL_RenderClear(renderer);

}



void SDLWindow::Present()
{
    SDL_RenderPresent(renderer);
}



void SDLWindow::SetColor(
    Uint8 r,
    Uint8 g,
    Uint8 b
)
{
    colorR = r;
    colorG = g;
    colorB = b;
}



void SDLWindow::FillRect(
    int x,
    int y,
    int w,
    int h
)
{
    SDL_SetRenderDrawColor(
        renderer,
        colorR,
        colorG,
        colorB,
        255
    );


    SDL_Rect rect = { x, y, w, h };

    SDL_RenderFillRect(
        renderer,
        &rect
    );
}



void SDLWindow::DrawGlyph(
    char c,
    int x,
    int y
)
{
    int index = (unsigned char)c - FirstGlyph;

    if (index <= 0 || index >= GlyphCount)
    {
        return;     // пробел и непечатные символы не рисуем
    }


    SDL_SetTextureColorMod(
        atlas,
        colorR,
        colorG,
        colorB
    );


    SDL_Rect src =
    {
        index * GlyphSize,
        0,
        GlyphSize,
        GlyphSize
    };

    SDL_Rect dst =
    {
        x,
        y,
        GlyphSize,
        GlyphSize
    };


    SDL_RenderCopy(
        renderer,
        atlas,
        &src,
        &dst
    );
}



void SDLWindow::DrawText(
    std::string text,
    int x,
    int y
)
{
    for (char c : text)
    {
        DrawGlyph(c, x, y);

        x += GlyphSize;
    }
}



void SDLWindow::PushKey(KeyEvent key)
{
    if (keys.size() < MaxQueuedKeys)
    {
        keys.push_back(key);
    }
}



void SDLWindow::PushCharacter(char c)
{
    PushKey(KeyEvent{ KeyCode::Character, c });
}



bool SDLWindow::ProcessEvents()
{

    SDL_Event event;


    while (SDL_PollEvent(&event))
    {

        if (event.type == SDL_QUIT)
        {
            return false;
        }

        // PC-режим: всё как скан-коды, текстовый ввод не нужен
        if (rawKeyboard)
        {
            switch (event.type)
            {
            case SDL_MOUSEMOTION:
                if (mouseCaptured)
                {
                    mouse.dx += event.motion.xrel;
                    mouse.dy += event.motion.yrel;
                    mouse.changed = true;
                }
                else
                {
                    pointerX = event.motion.x;
                    pointerY = event.motion.y;
                    pointerInside = true;
                }
                continue;

            case SDL_MOUSEBUTTONDOWN:
            case SDL_MOUSEBUTTONUP:
            {
                bool down = event.type == SDL_MOUSEBUTTONDOWN;

                // первый щелчок только захватывает мышь (если его не забрала строка управления)
                if (!mouseCaptured)
                {
                    if (down && onUiClick && onUiClick(event.button.x, event.button.y, event.button.button))
                    {
                        continue;
                    }

                    if (down && event.button.button == SDL_BUTTON_LEFT)
                    {
                        CaptureMouse(true);
                    }

                    continue;
                }

                uint8_t bit = event.button.button == SDL_BUTTON_LEFT ? 1 :
                    (event.button.button == SDL_BUTTON_RIGHT ? 2 :
                    (event.button.button == SDL_BUTTON_MIDDLE ? 4 : 0));

                mouse.buttons = down ? (uint8_t)(mouse.buttons | bit) : (uint8_t)(mouse.buttons & ~bit);
                mouse.changed = true;
                continue;
            }

            case SDL_MOUSEWHEEL:
                if (mouseCaptured)
                {
                    mouse.wheel += event.wheel.y;
                    mouse.changed = true;
                }
                continue;

            case SDL_WINDOWEVENT:
                if (event.window.event == SDL_WINDOWEVENT_FOCUS_LOST)
                {
                    CaptureMouse(false);
                }

                if (event.window.event == SDL_WINDOWEVENT_LEAVE)
                {
                    pointerInside = false;
                }

                if (event.window.event == SDL_WINDOWEVENT_RESIZED &&
                    (event.window.data1 != programW || event.window.data2 != programH))
                {
                    userResized = true;
                }

                // Окно занимает всю доступную область; логический размер остаётся
                // пропорциональным гостевому кадру, SDL масштабирует его в framebuffer.
                continue;

            default:
                break;
            }

            if ((event.type == SDL_KEYDOWN || event.type == SDL_KEYUP) && rawKeys.size() < MaxQueuedKeys)
            {
                SDL_Keymod mod = SDL_GetModState();

                rawKeys.push_back(RawKey{
                    event.key.keysym.scancode,
                    event.type == SDL_KEYDOWN,
                    (mod & KMOD_CTRL) != 0,
                    (mod & KMOD_ALT) != 0 });
            }

            continue;
        }


        // управляющие клавиши (включая автоповтор, поэтому стрелки можно держать)
        if (event.type == SDL_KEYDOWN)
        {
            SDL_Keycode sym = event.key.keysym.sym;

            switch (sym)
            {
            case SDLK_RETURN:
            case SDLK_KP_ENTER:
                PushKey(KeyEvent{ KeyCode::Enter, 0 });
                break;

            case SDLK_BACKSPACE:
                PushKey(KeyEvent{ KeyCode::Backspace, 0 });
                break;

            case SDLK_DELETE:
                PushKey(KeyEvent{ KeyCode::Delete, 0 });
                break;

            case SDLK_LEFT:
                PushKey(KeyEvent{ KeyCode::Left, 0 });
                break;

            case SDLK_RIGHT:
                PushKey(KeyEvent{ KeyCode::Right, 0 });
                break;

            case SDLK_UP:
                PushKey(KeyEvent{ KeyCode::Up, 0 });
                break;

            case SDLK_DOWN:
                PushKey(KeyEvent{ KeyCode::Down, 0 });
                break;

            case SDLK_HOME:
                PushKey(KeyEvent{ KeyCode::Home, 0 });
                break;

            case SDLK_END:
                PushKey(KeyEvent{ KeyCode::End, 0 });
                break;

            case SDLK_ESCAPE:
                PushKey(KeyEvent{ KeyCode::Escape, 0 });
                break;

            default:
                break;
            }
        }


        // печатные символы (учитывают Shift и раскладку)
        if (event.type == SDL_TEXTINPUT)
        {
            for (const char* p = event.text.text; *p; p++)
            {
                unsigned char c = (unsigned char)*p;

                if (c >= 32 && c < 127)
                {
                    PushCharacter((char)c);
                }
            }
        }

    }


    return true;

}



KeyEvent SDLWindow::GetKey()
{

    if (keys.empty())
    {
        return KeyEvent{ KeyCode::None, 0 };
    }


    KeyEvent key = keys.front();

    keys.pop_front();

    return key;

}



void SDLWindow::SetTitle(
    const std::string& title
)
{
    if (window != nullptr)
    {
        SDL_SetWindowTitle(window, title.c_str());
    }
}



void SDLWindow::SetRawKeyboard(bool on)
{
    rawKeyboard = on;

    rawKeys.clear();

    if (on)
    {
        SDL_StopTextInput();
    }
    else
    {
        SDL_StartTextInput();
    }
}



bool SDLWindow::PopRawKey(RawKey& key)
{
    if (rawKeys.empty())
    {
        return false;
    }

    key = rawKeys.front();

    rawKeys.pop_front();

    return true;
}



void SDLWindow::PresentPixels(
    const uint32_t* pixels,
    int width,
    int height
)
{
    if (!renderer || width <= 0 || height <= 0)
    {
        return;
    }

    if (!frame || width != frameWidth || height != frameHeight)
    {
        if (frame)
        {
            SDL_DestroyTexture(frame);
        }

        frame = SDL_CreateTexture(
            renderer,
            SDL_PIXELFORMAT_ARGB8888,
            SDL_TEXTUREACCESS_STREAMING,
            width,
            height
        );

        frameWidth = width;
        frameHeight = height;

        // экран 4:3, как у монитора VGA; масштаб любой (не только целый)
        // широкие режимы (132 колонки, 1024x768) не сжимаются до 640x480
        int logical = width > 640 ? width : 640;

        viewWidth = logical;
        viewHeight = logical * 3 / 4;

        // режимы выше 4:3 (1280x1024 = 5:4) и графика SVGA любых пропорций (16:9, 16:10) — как есть, точки
        // квадратные; текстовые режимы и низкие разрешения — 4:3, как на мониторе VGA
        if ((width > 640 && height * 4 > width * 3) || (width >= 800 && height >= 600))
        {
            viewHeight = height;
        }

        SDL_RenderSetIntegerScale(renderer, SDL_FALSE);
        SDL_RenderSetLogicalSize(renderer, viewWidth, viewHeight);

        // окно — под пропорции кадра (без широких чёрных полос), если оно не на весь экран и не развёрнуто
        Uint32 flags = SDL_GetWindowFlags(window);

        if (!(flags & (SDL_WINDOW_FULLSCREEN | SDL_WINDOW_FULLSCREEN_DESKTOP | SDL_WINDOW_MAXIMIZED)))
        {
            int w = 0;
            int h = 0;

            SDL_GetWindowSize(window, &w, &h);

            int wantH = w * viewHeight / viewWidth + dock;

            SDL_Rect usable = {};

            if (SDL_GetDisplayUsableBounds(SDL_GetWindowDisplayIndex(window), &usable) == 0 && wantH > usable.h - 40)
            {
                wantH = usable.h - 40;
                w = (wantH - dock) * viewWidth / viewHeight;
            }

            if (std::abs(wantH - h) > 2)
            {
                programW = w;
                programH = wantH;
                SDL_SetWindowSize(window, w, wantH);
            }
        }
    }

    if (!frame)
    {
        return;
    }

    SDL_UpdateTexture(frame, nullptr, pixels, width * 4);

    // Используем всю область окна. Без фиксированного viewport SDL оставляет
    // лишнюю область при изменении размера окна или переходе на другой DPI.
    SDL_RenderSetViewport(renderer, nullptr);
    SDL_RenderSetScale(renderer, 1.0f, 1.0f);
    SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255);
    SDL_RenderClear(renderer);

    if (dock > 0)
    {
        // закреплённая панель: кадр — по центру области над ней, с сохранением пропорций
        int outW = 0;
        int outH = 0;

        SDL_RenderSetLogicalSize(renderer, 0, 0);
        SDL_RenderSetViewport(renderer, nullptr);
        SDL_RenderSetScale(renderer, 1.0f, 1.0f);
        SDL_GetRendererOutputSize(renderer, &outW, &outH);
        SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255);
        SDL_RenderClear(renderer);

        int areaH = std::max(1, outH - dock);
        int w = outW;
        int h = (int)((int64_t)w * viewHeight / viewWidth);

        if (h > areaH)
        {
            h = areaH;
            w = (int)((int64_t)h * viewWidth / viewHeight);
        }

        SDL_Rect dst = { (outW - w) / 2, (areaH - h) / 2, w, h };
        SDL_RenderCopy(renderer, frame, nullptr, &dst);
        SDL_RenderSetLogicalSize(renderer, viewWidth, viewHeight);
    }
    else
    {
        // кадр на всю логическую область (640x480 или шире для режимов SVGA)
        SDL_RenderCopy(renderer, frame, nullptr, nullptr);
    }

    // строки CRT: каждая вторая строка вывода затемнена, как на старом мониторе
    if (crtLines)
    {
        int outW = 0;
        int outH = 0;

        SDL_RenderSetLogicalSize(renderer, 0, 0);
        SDL_GetRendererOutputSize(renderer, &outW, &outH);

        if (outW > 0 && outH > 0)
        {
            if (!scanlines || scanlinesHeight != outH)
            {
                if (scanlines)
                {
                    SDL_DestroyTexture(scanlines);
                }

                scanlines = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, 1, outH);
                scanlinesHeight = outH;

                if (scanlines)
                {
                    SDL_SetTextureBlendMode(scanlines, SDL_BLENDMODE_BLEND);

                    std::vector<uint32_t> rows(outH);

                    for (int y = 0; y < outH; y++)
                    {
                        rows[y] = (y & 1) ? 0x3D000000u : 0u;
                    }

                    SDL_UpdateTexture(scanlines, nullptr, rows.data(), 4);
                }
            }

            if (scanlines)
            {
                SDL_Rect dst = { 0, 0, outW, outH };
                SDL_RenderCopy(renderer, scanlines, nullptr, &dst);
            }
        }

        SDL_RenderSetLogicalSize(renderer, viewWidth, viewHeight);
    }

    // строка управления внизу
    if (overlay && overlayShown > 0 && !overlayHd)
    {
        SDL_Rect dst = { 0, viewHeight - overlayShown, viewWidth, overlayShown };
        SDL_Rect src = { 0, 0, overlayWidth, overlayShown };

        SDL_RenderCopy(renderer, overlay, &src, &dst);
    }

    // она же в пикселях окна: без логического масштаба, выдвигается снизу
    if (overlay && overlayHd && overlayHdShown > 0)
    {
        int outW = 0;
        int outH = 0;

        SDL_RenderSetLogicalSize(renderer, 0, 0);
        SDL_RenderSetViewport(renderer, nullptr);
        SDL_RenderSetScale(renderer, 1.0f, 1.0f);
        SDL_GetRendererOutputSize(renderer, &outW, &outH);

        SDL_Rect dst = { 0, outH - overlayHdShown, overlayWidth, overlayShown };
        SDL_Rect src = { 0, 0, overlayWidth, overlayShown };

        SDL_SetTextureAlphaMod(overlay, overlayAlpha);
        SDL_RenderCopy(renderer, overlay, &src, &dst);
        SDL_SetTextureAlphaMod(overlay, 255);

        SDL_RenderSetLogicalSize(renderer, viewWidth, viewHeight);
    }

    SDL_RenderPresent(renderer);
}



void SDLWindow::SetOverlayHd(const uint32_t* pixels, int w, int h, int shown, uint8_t alpha)
{
    SetOverlay(pixels, w, h);

    overlayHd = pixels && h > 0;
    overlayHdShown = shown;
    overlayAlpha = alpha;
}


void SDLWindow::SetCrtLines(bool on)
{
    crtLines = on;
}


void SDLWindow::OutputSize(int& w, int& h) const
{
    w = 0;
    h = 0;

    if (renderer)
    {
        SDL_GetRendererOutputSize(renderer, &w, &h);
    }
}


bool SDLWindow::WindowPointer(int& x, int& y) const
{
    if (!pointerInside || mouseCaptured || !window)
    {
        return false;
    }

    SDL_GetMouseState(&x, &y);

    // окно с HiDPI: точки окна -> точки вывода
    int ww = 0;
    int wh = 0;
    int ow = 0;
    int oh = 0;

    SDL_GetWindowSize(window, &ww, &wh);
    OutputSize(ow, oh);

    if (ww > 0 && wh > 0 && (ow != ww || oh != wh))
    {
        x = x * ow / ww;
        y = y * oh / wh;
    }

    return true;
}


void SDLWindow::SetOverlay(const uint32_t* pixels, int w, int h)
{
    overlayShown = 0;
    overlayHd = false;

    if (h <= 0 || w <= 0 || !renderer)
    {
        return;
    }

    if (!overlay || overlayWidth != w || overlayHeight < h)
    {
        if (overlay)
        {
            SDL_DestroyTexture(overlay);
        }

        overlay = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, w, h);
        overlayWidth = w;
        overlayHeight = h;

        if (!overlay)
        {
            return;
        }

        SDL_SetTextureBlendMode(overlay, SDL_BLENDMODE_BLEND);
    }

    SDL_Rect rect = { 0, 0, w, h };

    SDL_UpdateTexture(overlay, &rect, pixels, w * 4);

    overlayShown = h;
}


void* SDLWindow::NativeHandle()
{
    SDL_SysWMinfo info;

    SDL_VERSION(&info.version);

    if (window && SDL_GetWindowWMInfo(window, &info))
    {
        return info.info.win.window;
    }

    return nullptr;
}


bool SDLWindow::TakeMouse(MouseState& out)
{
    out = mouse;

    mouse.dx = 0;
    mouse.dy = 0;
    mouse.wheel = 0;
    mouse.changed = false;

    return mouseCaptured;
}



void SDLWindow::CaptureMouse(bool on)
{
    if (on == mouseCaptured)
    {
        return;
    }

    mouseCaptured = on;

    SDL_SetRelativeMouseMode(on ? SDL_TRUE : SDL_FALSE);
    SDL_SetWindowGrab(window, on ? SDL_TRUE : SDL_FALSE);
    SDL_SetWindowKeyboardGrab(window, on ? SDL_TRUE : SDL_FALSE);

    if (!on)
    {
        // отпущенная мышь не держит кнопки гостя
        mouse.buttons = 0;
        mouse.changed = true;
    }
}



void SDLWindow::FitWindow43()
{
    if (!window)
    {
        return;
    }

    SDL_Rect usable;

    int height = 720;

    if (SDL_GetDisplayUsableBounds(SDL_GetWindowDisplayIndex(window), &usable) == 0)
    {
        height = usable.h - 80;
    }

    if (height > 960)
    {
        height = 960;
    }

    if (height < 480)
    {
        height = 480;
    }

    int width = height * 4 / 3;

    programW = width;
    programH = height;
    SDL_SetWindowSize(window, width, height);
    SDL_SetWindowPosition(window, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
}



bool SDLWindow::IsFullscreen() const
{
    return window && (SDL_GetWindowFlags(window) & (SDL_WINDOW_FULLSCREEN | SDL_WINDOW_FULLSCREEN_DESKTOP)) != 0;
}


bool SDLWindow::TakeResize(int& w, int& h)
{
    if (!userResized || !window)
    {
        return false;
    }

    userResized = false;
    SDL_GetWindowSize(window, &w, &h);
    h -= dock;
    return w > 0 && h > 0;
}

void SDLWindow::ToggleFullscreen()
{
    if (!window)
    {
        return;
    }

    bool full = (SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN_DESKTOP) != 0;

    SDL_SetWindowFullscreen(window, full ? 0 : SDL_WINDOW_FULLSCREEN_DESKTOP);
}



void SDLWindow::Shutdown()
{
    if (frame)
        SDL_DestroyTexture(frame);

    frame = nullptr;

    if (scanlines)
        SDL_DestroyTexture(scanlines);

    scanlines = nullptr;

    if (atlas)
        SDL_DestroyTexture(atlas);

    if (renderer)
        SDL_DestroyRenderer(renderer);

    if (window)
        SDL_DestroyWindow(window);

    atlas = nullptr;
    renderer = nullptr;
    window = nullptr;

    SDL_Quit();
}



void SDLWindow::ResetView()
{
    if (frame)
    {
        SDL_DestroyTexture(frame);
        frame = nullptr;
    }

    frameWidth = 0;
    frameHeight = 0;
    onUiClick = nullptr;

    SDL_RenderSetIntegerScale(renderer, SDL_TRUE);
    SDL_RenderSetLogicalSize(renderer, LogicalWidth, LogicalHeight);
    SDL_ShowCursor(SDL_ENABLE);
}
