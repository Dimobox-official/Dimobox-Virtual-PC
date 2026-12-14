#pragma once

#include <string>
#include <vector>

#include "Input.h"


class VGA;


// Настройки BIOS: список образов дисков в порядке загрузки.
// Хранятся в текстовом файле bios.cfg рядом с программой (строка: 1|путь или 0|путь).
// Первый включённый образ с сигнатурой DIMO — загрузочный.

class BiosSettings
{

public:

    struct Entry
    {
        std::string path;

        bool enabled;
    };


    std::vector<Entry> entries;


    // один образ DimoboxOS.dmb, включён
    static BiosSettings Default();

    // false, если файла нет или он не читается (тогда вызывающий берёт Default)
    bool Load(
        const std::string& file
    );

    bool Save(
        const std::string& file
    ) const;

    // false: уже в списке, или файл не образ DimoboxOS
    bool Add(
        const std::string& path
    );

    void Remove(
        size_t index
    );

    void Toggle(
        size_t index
    );

    // сдвиг в порядке загрузки; false, если сдвинуть нельзя
    bool MoveUp(
        size_t index
    );

    bool MoveDown(
        size_t index
    );

    // индекс первого включённого загрузочного образа; -1, если нет
    int FindBootable() const;

    static bool IsDimoboxImage(
        const std::string& path
    );

};



// Экран SETUP: состояние и обработка клавиш отделены от SDL, поэтому тестируются напрямую.
// Клавиши: Up/Down — выбор; + / - — порядок; Пробел — вкл/выкл; Delete — удалить;
// A — добавить образ (путь, Enter подтверждает, Esc отменяет); S — сохранить и выйти;
// Esc — выйти без сохранения.

class SetupScreen
{

private:

    BiosSettings& settings;

    size_t selected = 0;

    bool adding = false;

    std::string input;

    std::string message;

    bool finished = false;

    bool saveRequested = false;


public:

    explicit SetupScreen(
        BiosSettings& target
    );


    void Handle(
        KeyEvent key
    );

    // postLine — строка результата POST (показывается в шапке)
    void Render(
        VGA& vga,
        const std::string& postLine
    ) const;


    bool Finished() const;

    bool SaveRequested() const;

    bool Adding() const;

    size_t Selected() const;

    const std::string& Message() const;

};
