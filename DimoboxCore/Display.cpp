#include "Display.h"
#include "SDLWindow.h"
#include "VGA.h"

#include <SDL2/SDL.h>


// сетка: 80x25 ячеек 8x12, глиф 8x8 внутри ячейки
static const int CellW = 8;
static const int CellH = 12;
static const int PadX = 8;
static const int PadY = 8;


namespace
{

    // палитра VGA (16 цветов): индекс из атрибута ячейки
    struct Rgb
    {
        Uint8 r;
        Uint8 g;
        Uint8 b;
    };

    const Rgb Palette[16] =
    {
        {   0,   0,   0 },  //  0 чёрный
        {   0,   0, 170 },  //  1 синий (фон BIOS)
        {   0, 255,  70 },  //  2 зелёный (оболочка DimoboxCore)
        {   0, 170, 170 },  //  3 бирюзовый (выделение)
        { 170,   0,   0 },  //  4 красный
        { 170,   0, 170 },  //  5 пурпурный
        { 170,  85,   0 },  //  6 коричневый
        { 170, 170, 170 },  //  7 серый
        {  85,  85,  85 },  //  8 тёмно-серый
        {  85,  85, 255 },  //  9 светло-синий
        {  85, 255,  85 },  // 10 светло-зелёный
        {  85, 255, 255 },  // 11 светло-бирюзовый
        { 255,  85,  85 },  // 12 светло-красный
        { 255,  85, 255 },  // 13 светло-пурпурный
        { 255, 255,  85 },  // 14 жёлтый
        { 255, 255, 255 }   // 15 белый
    };

}



Display::Display(SDLWindow& target)
    : window(target)
{
}



void Display::Draw(VGA& vga)
{

    char cells[VGA::Columns * VGA::Rows];

    unsigned char attrs[VGA::Columns * VGA::Rows];

    int cursorX = 0;
    int cursorY = 0;


    vga.Snapshot(
        cells,
        cursorX,
        cursorY
    );

    vga.SnapshotAttrs(attrs);


    window.Clear();


    // рамка
    const int W = SDLWindow::LogicalWidth;
    const int H = SDLWindow::LogicalHeight;

    window.SetColor(0, 90, 30);

    window.FillRect(2, 2, W - 4, 1);
    window.FillRect(2, H - 3, W - 4, 1);
    window.FillRect(2, 2, 1, H - 4);
    window.FillRect(W - 3, 2, 1, H - 4);


    // фон и текст по ячейкам: фон цветом bg, глиф цветом fg
    for (int y = 0; y < VGA::Rows; y++)
    {
        for (int x = 0; x < VGA::Columns; x++)
        {
            int index = y * VGA::Columns + x;

            const Rgb& background = Palette[(attrs[index] >> 4) & 0x0F];

            const Rgb& foreground = Palette[attrs[index] & 0x0F];

            int cellX = PadX + x * CellW;
            int cellY = PadY + y * CellH;

            // чёрный фон уже нарисован очисткой окна
            if (background.r != 0 || background.g != 0 || background.b != 0)
            {
                window.SetColor(background.r, background.g, background.b);

                window.FillRect(cellX, cellY, CellW, CellH);
            }

            window.SetColor(foreground.r, foreground.g, foreground.b);

            window.DrawGlyph(cells[index], cellX, cellY + 2);
        }
    }


    // мигающий курсор (цветом текста ячейки под курсором)
    if ((SDL_GetTicks() / 500) % 2 == 0)
    {
        const Rgb& cursorColor = Palette[attrs[cursorY * VGA::Columns + cursorX] & 0x0F];

        window.SetColor(cursorColor.r, cursorColor.g, cursorColor.b);

        window.FillRect(
            PadX + cursorX * CellW,
            PadY + cursorY * CellH + 2 + 7,
            CellW,
            2
        );
    }


    window.Present();

}
