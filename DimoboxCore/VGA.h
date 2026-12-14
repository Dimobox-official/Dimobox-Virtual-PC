#pragma once

#include <mutex>
#include <string>


// Текстовый буфер 80x25. Каждая ячейка — символ и атрибут: младшие 4 бита — цвет текста,
// старшие — цвет фона (индексы палитры VGA, см. Display.cpp). Shell/CPU пишут из потока CPU,
// Display читает снимок из главного потока — доступ защищён мьютексом.

class VGA
{

public:

    static const int Columns = 80;

    static const int Rows = 25;

    // зелёный на чёрном: цвета оболочки DimoboxCore
    static const unsigned char DefaultAttr = 0x02;


    // атрибут: цвет текста fg (0..15) и фона bg (0..15)
    static unsigned char MakeAttr(
        unsigned char fg,
        unsigned char bg
    )
    {
        return (unsigned char)(((bg & 0x0F) << 4) | (fg & 0x0F));
    }


private:

    char screen[Columns * Rows];

    unsigned char attrs[Columns * Rows];

    // атрибут для всего нового текста, очистки и прокрутки
    unsigned char currentAttr;

    int cursorX;

    int cursorY;

    // true — дублировать экран в консоль при Render() (отладка)
    bool consoleMirror;

    // сколько раз экран прокручивался вверх (нужно Shell для якоря строки ввода)
    int scrollCount;

    mutable std::recursive_mutex lock;


    void PutRaw(unsigned char c);

    void NewLine();

    void ScrollUp();


public:
    // не nullptr — всё, что печатается, ещё и дописывается сюда (консоль графической оболочки)
    std::string* capture = nullptr;


    VGA();


    void Write(
        int address,
        unsigned char value
    );


    void Print(
        const char* text
    );


    void PutChar(
        unsigned char c
    );


    void Backspace();


    void Scroll();


    // очищает экран всем текущим атрибутом
    void Clear();


    void Render();


    char GetChar(
        int x,
        int y
    );


    // атрибут ячейки (x, y); вне экрана — DefaultAttr
    unsigned char GetAttr(
        int x,
        int y
    );


    // текущий атрибут нового текста
    void SetAttr(
        unsigned char attr
    );

    unsigned char CurrentAttr() const;

    // возвращает атрибут по умолчанию (зелёный на чёрном)
    void ResetAttr();


    // цвет всей строки y (символы не меняются)
    void FillRow(
        int y,
        unsigned char attr
    );


    // копия буфера (Columns*Rows) и позиция курсора
    void Snapshot(
        char* out,
        int& x,
        int& y
    );


    // копия атрибутов (Columns*Rows)
    void SnapshotAttrs(
        unsigned char* out
    );


    int CursorX();

    int CursorY();


    // ставит курсор в (x, y); координаты не проверяются
    void SetCursor(
        int x,
        int y
    );


    // очищает ячейки от (x, y) до конца экрана
    void ClearFrom(
        int x,
        int y
    );


    int ScrollCount();


    void SetConsoleMirror(
        bool enabled
    );

};
