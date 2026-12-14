#pragma once


// Клавиши, которые SDL передаёт в DimoboxOS.
// Обычный текст приходит как Character (символ в ch),
// управляющие клавиши получают собственный код и ch не используют.

enum class KeyCode : unsigned char
{
    None,

    Character,

    Enter,

    Backspace,

    Delete,

    Left,

    Right,

    Up,

    Down,

    Home,

    End,

    Escape
};


struct KeyEvent
{
    KeyCode code;

    char ch;
};
