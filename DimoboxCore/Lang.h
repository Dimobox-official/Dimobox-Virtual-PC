#pragma once

#include <cstdint>
#include <string>


// Языки интерфейса: менеджер, BIOS Dimobox, оболочка Dimobox Core.
// Выбор хранится в реестре (HKCU\Software\Dimobox, Language); по умолчанию — язык Windows.
// Строки в коде — на английском; перевод ищется по английскому тексту (без & и без части после табуляции).

namespace Lang
{
    static const int Count = 10;

    // коды: en ru uk de fr es pt pl tr zh
    const char* Code(int index);

    // название языка на нём самом (для меню)
    const wchar_t* Name(int index);

    int Current();

    void Set(int index);

    // язык только для этого запуска, без записи в реестр (тесты)
    void Override(int index);

    // перевод в UTF-8 (или исходная строка)
    const char* Tr(const char* english);

    // строка интерфейса целиком или по частям (известное начало и конец вокруг имени файла, числа)
    std::string TrText(const std::string& text);

    // перевод для Win32 (менеджер): & и «\tКлавиши» сохраняются по смыслу; указатель живёт до конца программы
    const wchar_t* TrW(const wchar_t* english);

    // кириллица в текстовом режиме и в оболочке: свои коды 80h..AFh, E0h..F9h (рамки B0h..DFh не трогаются)
    bool NeedsCyrillic();

    // UTF-8 -> однобайтовые коды для шрифта Dimobox (CP437 + кириллица на месте букв)
    std::string ToScreen(const std::string& utf8);

    // шрифт 8 x height: CP437, а для русского и украинского — с кириллицей (из шрифта Windows)
    const uint8_t* ScreenFont(int height);
    // самопроверка шрифта экрана: число строк, где буквы стали «?» (список — в report)
    int CheckScreenText(std::string* report);
}
