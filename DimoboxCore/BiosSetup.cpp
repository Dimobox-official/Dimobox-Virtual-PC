#include "BiosSetup.h"
#include "VGA.h"

#include <fstream>
#include <utility>


namespace
{

    const size_t MaxRows = 12;

    const int ListRow = 7;

    const int ListX = 31;

    const int ListWidth = 46;

    const int MaxPathWidth = 32;


    // Цвета SETUP в духе AMI/Award: синий экран, серый заголовок, жёлтые подписи
    const unsigned char ColorBase = VGA::MakeAttr(15, 1);

    const unsigned char ColorTitle = VGA::MakeAttr(0, 7);

    const unsigned char ColorHeading = VGA::MakeAttr(14, 1);

    const unsigned char ColorFrame = VGA::MakeAttr(7, 1);

    const unsigned char ColorSelected = VGA::MakeAttr(0, 3);

    const unsigned char ColorDisabled = VGA::MakeAttr(7, 1);


    // строка с позиционированием и цветом; обрезается до 79 символов, чтобы не было переноса
    void PrintAt(
        VGA& vga,
        int x,
        int y,
        const std::string& text,
        unsigned char attr
    )
    {
        int room = VGA::Columns - x - 1;

        if (room <= 0)
        {
            return;
        }

        vga.SetCursor(x, y);

        vga.SetAttr(attr);

        vga.Print(text.substr(0, (size_t)room).c_str());
    }

}



BiosSettings BiosSettings::Default()
{
    BiosSettings settings;

    settings.entries.push_back(Entry{ "DimoboxOS.dmb", true });

    return settings;
}



bool BiosSettings::Load(
    const std::string& file
)
{
    std::ifstream in(file);

    if (!in)
    {
        return false;
    }

    entries.clear();

    std::string line;

    while (std::getline(in, line))
    {
        if (!line.empty() && line.back() == '\r')
        {
            line.pop_back();
        }

        // формат: 1|путь или 0|путь; битые строки пропускаются
        if (line.size() < 3 || line[1] != '|')
        {
            continue;
        }

        if (line[0] != '0' && line[0] != '1')
        {
            continue;
        }

        entries.push_back(Entry{ line.substr(2), line[0] == '1' });
    }

    return true;
}



bool BiosSettings::Save(
    const std::string& file
) const
{
    std::ofstream out(file, std::ios::trunc);

    if (!out)
    {
        return false;
    }

    for (const Entry& e : entries)
    {
        out << (e.enabled ? '1' : '0') << '|' << e.path << '\n';
    }

    return out.good();
}



bool BiosSettings::Add(
    const std::string& path
)
{
    for (const Entry& e : entries)
    {
        if (e.path == path)
        {
            return false;
        }
    }

    if (!IsDimoboxImage(path))
    {
        return false;
    }

    entries.push_back(Entry{ path, true });

    return true;
}



void BiosSettings::Remove(
    size_t index
)
{
    if (index < entries.size())
    {
        entries.erase(entries.begin() + index);
    }
}



void BiosSettings::Toggle(
    size_t index
)
{
    if (index < entries.size())
    {
        entries[index].enabled = !entries[index].enabled;
    }
}



bool BiosSettings::MoveUp(
    size_t index
)
{
    if (index == 0 || index >= entries.size())
    {
        return false;
    }

    std::swap(entries[index - 1], entries[index]);

    return true;
}



bool BiosSettings::MoveDown(
    size_t index
)
{
    if (index + 1 >= entries.size())
    {
        return false;
    }

    std::swap(entries[index], entries[index + 1]);

    return true;
}



int BiosSettings::FindBootable() const
{
    for (size_t i = 0; i < entries.size(); i++)
    {
        if (entries[i].enabled && IsDimoboxImage(entries[i].path))
        {
            return (int)i;
        }
    }

    return -1;
}



// Образ DimoboxOS: заголовок начинается с 'D','I','M','O' и не короче 6 байт
bool BiosSettings::IsDimoboxImage(
    const std::string& path
)
{
    std::ifstream in(path, std::ios::binary);

    if (!in)
    {
        return false;
    }

    char magic[4] = { 0, 0, 0, 0 };

    in.read(magic, 4);

    return in.gcount() == 4 &&
        magic[0] == 'D' && magic[1] == 'I' &&
        magic[2] == 'M' && magic[3] == 'O';
}



SetupScreen::SetupScreen(
    BiosSettings& target
)
    : settings(target)
{
}



void SetupScreen::Handle(
    KeyEvent key
)
{
    if (finished)
    {
        return;
    }


    if (adding)
    {
        switch (key.code)
        {

        case KeyCode::Character:
            if (key.ch >= 32 && key.ch < 127)
            {
                input += key.ch;
            }
            break;

        case KeyCode::Backspace:
            if (!input.empty())
            {
                input.pop_back();
            }
            break;

        case KeyCode::Enter:
            if (settings.Add(input))
            {
                message = "Added: " + input;
            }
            else if (!BiosSettings::IsDimoboxImage(input))
            {
                message = "Not a DimoboxOS image: " + input;
            }
            else
            {
                message = "Already in the list";
            }

            adding = false;
            input.clear();
            break;

        case KeyCode::Escape:
            adding = false;
            input.clear();
            message.clear();
            break;

        default:
            break;

        }

        return;
    }


    switch (key.code)
    {

    case KeyCode::Up:
        if (selected > 0)
        {
            selected--;
        }
        break;

    case KeyCode::Down:
        if (selected + 1 < settings.entries.size())
        {
            selected++;
        }
        break;

    case KeyCode::Delete:
        if (selected < settings.entries.size())
        {
            settings.Remove(selected);

            if (selected > 0 && selected >= settings.entries.size())
            {
                selected--;
            }

            message = "Removed from the boot list";
        }
        break;

    case KeyCode::Escape:
        finished = true;
        saveRequested = false;
        break;

    case KeyCode::Character:
        switch (key.ch)
        {

        case 'a':
        case 'A':
            adding = true;
            input.clear();
            message.clear();
            break;

        case 's':
        case 'S':
            finished = true;
            saveRequested = true;
            break;

        case ' ':
            settings.Toggle(selected);
            break;

        case '+':
            if (settings.MoveUp(selected))
            {
                selected--;
            }
            break;

        case '-':
            if (settings.MoveDown(selected))
            {
                selected++;
            }
            break;

        default:
            break;

        }
        break;

    default:
        break;

    }
}



// Экран: шапка, рамка, слева подсказки клавиш, справа список загрузки, внизу строка помощи
void SetupScreen::Render(
    VGA& vga,
    const std::string& postLine
) const
{
    vga.SetAttr(ColorBase);

    vga.Clear();


    // шапка и строка помощи
    vga.FillRow(0, ColorTitle);

    PrintAt(vga, 2, 0, "DimoboxCore BIOS Setup Utility", ColorTitle);

    vga.FillRow(24, ColorTitle);

    PrintAt(vga, 1, 24, "Esc Exit   S Save & exit   A Add disk   Del Remove   Space Enable   +/- Priority",
        ColorTitle);

    PrintAt(vga, 3, 1, postLine, ColorBase);


    // рамка
    std::string bar = "+" + std::string(76, '-') + "+";

    PrintAt(vga, 1, 3, bar, ColorFrame);

    PrintAt(vga, 1, 21, bar, ColorFrame);

    for (int y = 4; y <= 20; y++)
    {
        PrintAt(vga, 1, y, "|", ColorFrame);

        PrintAt(vga, 78, y, "|", ColorFrame);
    }


    // слева: подсказки клавиш
    PrintAt(vga, 4, 5, "Keys", ColorHeading);

    const char* keys[] =
    {
        "Up/Down   select",
        "+ / -     priority",
        "Space     enable",
        "Del       remove",
        "A         add image",
        "S         save",
        "Esc       exit"
    };

    for (int i = 0; i < 7; i++)
    {
        PrintAt(vga, 4, 6 + i, keys[i], ColorBase);
    }


    // справа: порядок загрузки
    PrintAt(vga, ListX, 5, "Boot priority", ColorHeading);

    PrintAt(vga, ListX, 6, std::string(ListWidth, '-'), ColorFrame);

    for (size_t i = 0; i < settings.entries.size() && i < MaxRows; i++)
    {
        const BiosSettings::Entry& e = settings.entries[i];

        std::string path = e.path.size() > (size_t)MaxPathWidth
            ? e.path.substr(0, MaxPathWidth - 3) + "..."
            : e.path;

        std::string line = std::string(" ")
            + std::to_string(i + 1) + ". ["
            + (e.enabled ? "x" : " ") + "] "
            + path;

        if (!BiosSettings::IsDimoboxImage(e.path))
        {
            line += " (not found)";
        }

        if (line.size() < (size_t)ListWidth)
        {
            line += std::string((size_t)ListWidth - line.size(), ' ');
        }

        unsigned char attr = i == selected
            ? ColorSelected
            : (e.enabled ? ColorBase : ColorDisabled);

        PrintAt(vga, ListX, ListRow + (int)i, line, attr);
    }

    if (settings.entries.empty())
    {
        PrintAt(vga, ListX, ListRow, "(no disk images: press A to add one)", ColorBase);
    }


    // строка ввода пути или сообщение
    if (adding)
    {
        PrintAt(vga, ListX, 19, "Image path: " + input + "_", ColorBase);
    }
    else
    {
        PrintAt(vga, ListX, 19, message, ColorHeading);
    }


    // внизу рамки: загрузочное устройство
    int boot = settings.FindBootable();

    PrintAt(vga, 3, 22, "Boot device: " + (boot >= 0
        ? settings.entries[boot].path
        : std::string("NONE")), ColorHeading);
}



bool SetupScreen::Finished() const
{
    return finished;
}



bool SetupScreen::SaveRequested() const
{
    return saveRequested;
}



bool SetupScreen::Adding() const
{
    return adding;
}



size_t SetupScreen::Selected() const
{
    return selected;
}



const std::string& SetupScreen::Message() const
{
    return message;
}
