#pragma once

#include "Input.h"

#include <deque>
#include <string>

class Bus;

class CPU;


// Разбор строки: "write hello.txt Hello world" ->
//   command = "write", arg1 = "hello.txt", rest = "Hello world"
struct ParsedCommand
{
    std::string command;

    std::string arg1;

    std::string rest;
};


ParsedCommand ParseCommand(
    const std::string& line
);


// Командная строка DIMO>.
//
// Логическое состояние: line (текст команды) и cursor (позиция 0..line.size()).
// Экран VGA не хранит состояние строки: при любом изменении строка
// перерисовывается целиком от якоря (anchorX, anchorY) — начала строки ввода.
class Shell
{

private:

    static const int MaxCommandLength = 255;

    static const size_t HistoryLimit = 16;


    std::string line;

    int cursor;

    // история выполненных команд, старые в начале
    std::deque<std::string> history;

    // history.size() означает «редактируем новую строку»
    size_t historyIndex;

    // незавершённая новая строка, пока пользователь листает историю
    std::string draft;

    // позиция начала строки ввода на экране VGA
    int anchorX;

    int anchorY;


    void PrintPrompt(Bus& bus);

    void Redraw(Bus& bus);

    void InsertCharacter(Bus& bus, char c);

    void HistoryPrevious(Bus& bus);

    void HistoryNext(Bus& bus);

    void Submit(Bus& bus);

    void Execute(
        Bus& bus,
        const std::string& text
    );


public:

    Shell();


    void Start(
        Bus& bus
    );


    void HandleKey(
        Bus& bus,
        KeyEvent key
    );

    void PrintHeader(Bus& bus);

    // команда, вывод которой возвращается строкой (консоль графической оболочки DimoboxOS)
    std::string RunCaptured(Bus& bus, const std::string& text);
};
