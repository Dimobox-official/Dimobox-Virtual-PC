#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "PcVolume.h"


class PcMachine;
class PcBios;


// Dimobox Core — встроенная оболочка PC-машины (как UEFI Shell).
// Открывается, если загрузиться не с чего (F1), или из логотипа / BIOS Setup.
// Видит все диски ВМ: A: дискета, C:, D: … разделы FAT жёсткого диска, следующая буква — CD (ISO 9660),
// X: — образ DimoboxOS (DimoFS). Команды: help, disks, dir, cd, type, copy, move, del, md, rd,
// boot, setup, reboot, cls, ver, mem, date, time, example и запуск программ .COM.
//
// Программы для оболочки — файлы .COM (как в DOS): загружаются в 2000:0100, сервисы — INT 21h
// (01, 02, 06, 07, 08, 09, 0A, 0B, 19, 25, 2A, 2C, 30, 35, 4C, DBh — сведения об оболочке) и INT 20h.
class PcCoreShell
{

public:

    PcCoreShell(PcMachine& machine, PcBios& bios);

    // экран приветствия, подключение дисков, приглашение
    void Start();

    // обработка клавиш (из цикла экранов BIOS)
    void Tick();

    // INT 20h / 21h запущенной программы
    void Service(uint8_t vector);

    bool ProgramRunning() const { return running; }

    // для тестов: выполнить команду, как будто её набрали
    void Execute(const std::string& command);

    // для тестов: последний вывод
    std::string lastOutput;

    // вывод только в lastOutput, без экрана (консоль в окне графической оболочки)
    bool quiet = false;

    // приглашение, например "C:\GAMES> "
    std::string PromptText();


    // ---- для графической оболочки ----

    struct DriveView
    {
        char letter;
        std::string kind;
        PcVolume* volume;
    };

    std::vector<DriveView> DriveList();

    void Remount() { Mount(); }

    // запустить программу из файлового менеджера (переходит в консоль)
    void RunFromGui(const std::string& fullPath);

    // текстовый режим консоли (команда mode)
    int textColumns = 80;
    int textRows = 25;

    // "132x50" -> 132, 50; false — такого режима нет
    static bool ParseTextMode(const std::string& text, int& columns, int& rows);

    bool startModeApplied = false;


private:

    PcMachine& m;
    PcBios& bios;

    struct Drive
    {
        char letter;
        std::string kind;
        std::unique_ptr<PcVolume> volume;
    };

    std::vector<Drive> drives;

    char current = 'A';

    std::map<char, std::string> cwd;

    std::string line;

    std::vector<std::string> history;

    int historyPos = 0;

    bool running = false;

    // INT 21h AH=0Ah: строка в процессе ввода
    std::string pendingInput;

    void Mount();

    void Prompt();

    void Out(const std::string& text, uint8_t attr = 0x07);

    Drive* Find(char letter);

    // путь с буквой диска или относительный -> диск и путь внутри тома
    bool Resolve(const std::string& arg, Drive*& drive, std::string& path);

    std::string Display(char letter, const std::string& path);

    bool Matches(const std::string& name, const std::string& pattern);

    void Dir(const std::string& arg);

    void ChangeDir(const std::string& arg);

    void Type(const std::string& arg);

    void Copy(const std::string& from, const std::string& to, bool move);

    void Delete(const std::string& arg);

    void MakeDir(const std::string& arg, bool remove);

    void Disks();

    void Help();

    void Example();

    bool RunProgram(const std::string& arg, const std::string& tail);

    // программа DimoboxOS (DEXE) на встроенном движке DimoboxOS; вывод переносится в консоль
    void RunDexe(const std::vector<uint8_t>& image, const std::string& name);

    void Mode(const std::string& arg);

    void Info(const std::string& what);

    void Assemble(const std::string& source, const std::string& output);

    void Touch(const std::string& arg, const std::string& text, bool write);

    void ProgramExit(int code);

    bool ReadKey(uint8_t& ascii, uint8_t& scan, bool wait);
};
