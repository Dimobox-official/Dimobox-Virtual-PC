#include "VGA.h"

#include <iostream>



VGA::VGA()
{
    cursorX = 0;

    cursorY = 0;

    consoleMirror = false;

    scrollCount = 0;

    currentAttr = DefaultAttr;


    for (int i = 0; i < Columns * Rows; i++)
    {
        screen[i] = ' ';

        attrs[i] = DefaultAttr;
    }
}



void VGA::NewLine()
{
    cursorX = 0;

    cursorY++;


    if (cursorY >= Rows)
    {
        ScrollUp();

        cursorY = Rows - 1;
    }
}



void VGA::ScrollUp()
{
    scrollCount++;

    for (int y = 1; y < Rows; y++)
    {
        for (int x = 0; x < Columns; x++)
        {
            screen[(y - 1) * Columns + x] =
                screen[y * Columns + x];

            attrs[(y - 1) * Columns + x] =
                attrs[y * Columns + x];
        }
    }


    for (int x = 0; x < Columns; x++)
    {
        screen[(Rows - 1) * Columns + x] = ' ';

        attrs[(Rows - 1) * Columns + x] = currentAttr;
    }
}



void VGA::PutRaw(unsigned char c)
{
    if (capture)
    {
        capture->push_back(c == '\r' ? '\n' : (char)c);
    }

    if (c == '\n' || c == '\r')
    {
        NewLine();

        return;
    }


    screen[cursorY * Columns + cursorX] = (char)c;

    attrs[cursorY * Columns + cursorX] = currentAttr;

    cursorX++;


    // перенос длинной строки
    if (cursorX >= Columns)
    {
        NewLine();
    }
}



void VGA::Write(
    int address,
    unsigned char value
)
{
    std::lock_guard<std::recursive_mutex> guard(lock);

    PutRaw(value);
}



void VGA::Print(
    const char* text
)
{
    std::lock_guard<std::recursive_mutex> guard(lock);

    for (int i = 0; text[i] != '\0'; i++)
    {
        PutRaw((unsigned char)text[i]);
    }
}



void VGA::PutChar(unsigned char c)
{
    std::lock_guard<std::recursive_mutex> guard(lock);

    if (c == '\b')
    {
        Backspace();

        return;
    }


    PutRaw(c);
}



void VGA::Backspace()
{
    std::lock_guard<std::recursive_mutex> guard(lock);

    if (cursorX > 0)
    {
        cursorX--;
    }
    else if (cursorY > 0)
    {
        // возврат на конец предыдущей (перенесённой) строки
        cursorY--;

        cursorX = Columns - 1;
    }
    else
    {
        return;
    }


    screen[cursorY * Columns + cursorX] = ' ';

    attrs[cursorY * Columns + cursorX] = currentAttr;
}



void VGA::Scroll()
{
    std::lock_guard<std::recursive_mutex> guard(lock);

    ScrollUp();

    if (cursorY > 0)
    {
        cursorY--;
    }
}



void VGA::Clear()
{
    std::lock_guard<std::recursive_mutex> guard(lock);

    for (int i = 0; i < Columns * Rows; i++)
    {
        screen[i] = ' ';

        attrs[i] = currentAttr;
    }


    cursorX = 0;

    cursorY = 0;
}



void VGA::Render()
{
    // Окно SDL перерисовывается Display каждый кадр.
    // Вывод в консоль — только по запросу (отладка).

    if (!consoleMirror)
    {
        return;
    }


    std::lock_guard<std::recursive_mutex> guard(lock);

    std::cout
        << "\n--- DIMOVGA ---\n";


    for (int y = 0; y < Rows; y++)
    {
        for (int x = 0; x < Columns; x++)
        {
            std::cout << screen[y * Columns + x];
        }

        std::cout << "\n";
    }
}



char VGA::GetChar(
    int x,
    int y
)
{
    std::lock_guard<std::recursive_mutex> guard(lock);

    if (x < 0 || x >= Columns)
        return ' ';


    if (y < 0 || y >= Rows)
        return ' ';


    return screen[y * Columns + x];
}



unsigned char VGA::GetAttr(
    int x,
    int y
)
{
    std::lock_guard<std::recursive_mutex> guard(lock);

    if (x < 0 || x >= Columns || y < 0 || y >= Rows)
    {
        return DefaultAttr;
    }

    return attrs[y * Columns + x];
}



void VGA::SetAttr(
    unsigned char attr
)
{
    std::lock_guard<std::recursive_mutex> guard(lock);

    currentAttr = attr;
}



unsigned char VGA::CurrentAttr() const
{
    std::lock_guard<std::recursive_mutex> guard(lock);

    return currentAttr;
}



void VGA::ResetAttr()
{
    std::lock_guard<std::recursive_mutex> guard(lock);

    currentAttr = DefaultAttr;
}



void VGA::FillRow(
    int y,
    unsigned char attr
)
{
    std::lock_guard<std::recursive_mutex> guard(lock);

    if (y < 0 || y >= Rows)
    {
        return;
    }

    for (int x = 0; x < Columns; x++)
    {
        attrs[y * Columns + x] = attr;
    }
}



void VGA::Snapshot(
    char* out,
    int& x,
    int& y
)
{
    std::lock_guard<std::recursive_mutex> guard(lock);

    for (int i = 0; i < Columns * Rows; i++)
    {
        out[i] = screen[i];
    }


    x = cursorX;

    y = cursorY;
}



void VGA::SnapshotAttrs(
    unsigned char* out
)
{
    std::lock_guard<std::recursive_mutex> guard(lock);

    for (int i = 0; i < Columns * Rows; i++)
    {
        out[i] = attrs[i];
    }
}



int VGA::CursorX()
{
    std::lock_guard<std::recursive_mutex> guard(lock);

    return cursorX;
}



int VGA::CursorY()
{
    std::lock_guard<std::recursive_mutex> guard(lock);

    return cursorY;
}



void VGA::SetCursor(
    int x,
    int y
)
{
    std::lock_guard<std::recursive_mutex> guard(lock);

    cursorX = x;

    cursorY = y;
}



void VGA::ClearFrom(
    int x,
    int y
)
{
    std::lock_guard<std::recursive_mutex> guard(lock);

    for (int i = y * Columns + x; i < Columns * Rows; i++)
    {
        screen[i] = ' ';

        attrs[i] = currentAttr;
    }
}



int VGA::ScrollCount()
{
    std::lock_guard<std::recursive_mutex> guard(lock);

    return scrollCount;
}



void VGA::SetConsoleMirror(
    bool enabled
)
{
    consoleMirror = enabled;
}
