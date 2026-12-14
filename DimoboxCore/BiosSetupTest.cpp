#include "BiosSetupTest.h"
#include "BiosSetup.h"
#include "Bus.h"
#include "VGA.h"
#include "VmConfig.h"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

namespace fs = std::filesystem;


static int failures = 0;


static void Check(bool ok, const char* what)
{
    std::cout
        << (ok ? "  [PASS] " : "  [FAIL] ")
        << what
        << "\n";

    if (!ok)
    {
        failures++;
    }
}



static const char* GoodImage = "bios_test_good.dmb";
static const char* BadImage = "bios_test_bad.bin";
static const char* ConfigFile = "bios_test.cfg";


// Файлы для тестов: образ DimoboxOS (заголовок DIMO) и обычный текстовый файл
static void MakeFiles()
{
    std::ofstream good(GoodImage, std::ios::binary);

    const char header[] = { 'D', 'I', 'M', 'O', 1, 1, (char)0xFF };

    good.write(header, sizeof(header));

    std::ofstream bad(BadImage, std::ios::binary);

    bad << "not a disk image";
}



static void RemoveFiles()
{
    std::remove(GoodImage);
    std::remove(BadImage);
    std::remove(ConfigFile);
}



static void TestList()
{
    BiosSettings def = BiosSettings::Default();

    Check(def.entries.size() == 1 && def.entries[0].path == "DimoboxOS.dmb" && def.entries[0].enabled,
        "default boot list: DimoboxOS.dmb, enabled");

    BiosSettings s;

    Check(s.Add(GoodImage) && s.entries.size() == 1 && s.FindBootable() == 0,
        "adding a DIMO image puts it in the list and makes it bootable");

    Check(!s.Add(GoodImage) && s.entries.size() == 1,
        "adding the same image twice is refused");

    Check(!s.Add(BadImage) && !s.Add("missing_image.dmb") && s.entries.size() == 1,
        "a file without the DIMO signature and a missing file are refused");

    s.Toggle(0);

    Check(s.FindBootable() == -1,
        "disabled image is not bootable: FindBootable = -1");

    s.Toggle(0);

    Check(s.FindBootable() == 0,
        "re-enabled image is bootable again");

    // порядок: сначала плохой (включён), затем хороший
    BiosSettings order;

    order.entries.push_back(BiosSettings::Entry{ BadImage, true });
    order.entries.push_back(BiosSettings::Entry{ GoodImage, true });

    Check(order.FindBootable() == 1,
        "FindBootable skips the enabled non-image and picks the next one");

    Check(order.MoveUp(1) && order.entries[0].path == GoodImage && order.FindBootable() == 0,
        "MoveUp moves the good image to the top of the boot order");

    Check(!order.MoveUp(0) && !order.MoveDown(1),
        "MoveUp on the first and MoveDown on the last entry do nothing");

    order.Remove(0);

    Check(order.entries.size() == 1 && order.entries[0].path == BadImage,
        "Remove deletes the entry at the given index");
}



static void TestConfigFile()
{
    BiosSettings s;

    s.Add(GoodImage);

    s.entries.push_back(BiosSettings::Entry{ "disk two.dmb", false });

    Check(s.Save(ConfigFile),
        "bios.cfg is written");

    BiosSettings loaded;

    Check(loaded.Load(ConfigFile) && loaded.entries.size() == 2 &&
        loaded.entries[0].path == GoodImage && loaded.entries[0].enabled &&
        loaded.entries[1].path == "disk two.dmb" && !loaded.entries[1].enabled,
        "bios.cfg round trip keeps order, paths with spaces and the enabled flag");

    BiosSettings missing;

    Check(!missing.Load("no_such_bios.cfg"),
        "loading a missing bios.cfg reports failure (the caller uses Default)");
}



static void TestSetupKeys()
{
    BiosSettings s;

    s.Add(GoodImage);

    s.entries.push_back(BiosSettings::Entry{ "second.dmb", true });

    SetupScreen screen(s);

    // Down, '+' — перенос выбранного вверх
    screen.Handle(KeyEvent{ KeyCode::Down, 0 });

    screen.Handle(KeyEvent{ KeyCode::Character, '+' });

    Check(s.entries[0].path == "second.dmb" && screen.Selected() == 0,
        "Down then '+' moves the selected entry up and follows it");

    // пробел — выключить выбранный
    screen.Handle(KeyEvent{ KeyCode::Character, ' ' });

    Check(!s.entries[0].enabled,
        "Space toggles the selected entry");

    // A: ввод пути, Enter добавляет; повтор — отказ с сообщением
    screen.Handle(KeyEvent{ KeyCode::Character, 'a' });

    Check(screen.Adding(),
        "'a' opens the image path input");

    for (char c : std::string(GoodImage))
    {
        screen.Handle(KeyEvent{ KeyCode::Character, c });
    }

    screen.Handle(KeyEvent{ KeyCode::Enter, 0 });

    Check(!screen.Adding() && s.entries.size() == 2 && screen.Message() == "Already in the list",
        "typing an existing path and Enter reports 'Already in the list'");

    screen.Handle(KeyEvent{ KeyCode::Character, 'a' });

    for (char c : std::string("nothing.dmb"))
    {
        screen.Handle(KeyEvent{ KeyCode::Character, c });
    }

    screen.Handle(KeyEvent{ KeyCode::Escape, 0 });

    Check(!screen.Adding() && s.entries.size() == 2 && !screen.Finished(),
        "Escape cancels the path input without leaving SETUP");

    // Delete удаляет выбранный
    screen.Handle(KeyEvent{ KeyCode::Delete, 0 });

    Check(s.entries.size() == 1 && screen.Selected() == 0,
        "Delete removes the selected entry");

    // Escape — выход без сохранения
    screen.Handle(KeyEvent{ KeyCode::Escape, 0 });

    Check(screen.Finished() && !screen.SaveRequested(),
        "Escape finishes SETUP without a save request");

    SetupScreen save(s);

    save.Handle(KeyEvent{ KeyCode::Character, 'S' });

    Check(save.Finished() && save.SaveRequested(),
        "'S' finishes SETUP with a save request");
}



static void TestRender()
{
    BiosSettings s;

    s.Add(GoodImage);

    SetupScreen screen(s);

    VGA vga;

    screen.Render(vga, "RAM 512 MB: OK");

    std::string row0;
    std::string row1;
    std::string row22;

    for (int x = 0; x < VGA::Columns; x++)
    {
        row0 += vga.GetChar(x, 0);
        row1 += vga.GetChar(x, 1);
        row22 += vga.GetChar(x, 22);
    }

    Check(row0.find("DimoboxCore BIOS Setup Utility") != std::string::npos,
        "SETUP screen title is on the first row");

    Check(row1.find("RAM 512 MB: OK") != std::string::npos,
        "POST result is shown under the title");

    Check(row22.find(GoodImage) != std::string::npos,
        "the boot device line names the bootable image");

    // цвета: шапка — чёрный на сером, выбранная строка списка — чёрный на бирюзовом
    Check(vga.GetAttr(0, 0) == VGA::MakeAttr(0, 7) && vga.GetAttr(70, 0) == VGA::MakeAttr(0, 7),
        "title row is black on grey");

    Check(vga.GetAttr(40, 7) == VGA::MakeAttr(0, 3) && vga.GetAttr(40, 9) == VGA::MakeAttr(15, 1),
        "selected boot entry is highlighted (black on cyan); the rest is white on blue");
}



// ---- настройки ВМ: vm.cfg, папка ВМ, RAM для POST ----

static void TestVmConfig()
{
    VmConfig good;

    Check(good.Validate().empty(),
        "default VM settings are valid (512 MB RAM, 16 MB video memory)");

    VmConfig noName;
    noName.name = "   ";

    Check(!noName.Validate().empty(),
        "a blank VM name is rejected");

    VmConfig badName;
    badName.name = "a/b";

    Check(!badName.Validate().empty(),
        "a name with a path separator is rejected");

    VmConfig tinyRam;
    tinyRam.ramMb = 8;

    Check(!tinyRam.Validate().empty(),
        "RAM below 16 MB is rejected");

    VmConfig noVram;
    noVram.vramMb = 0;

    Check(!noVram.Validate().empty(),
        "video memory of 0 MB is rejected");

    // папка ВМ: создаётся с vm.cfg, bios.cfg и образом DimoboxOS.dmb
    fs::path original = fs::current_path();

    VmConfig made;
    made.name = "Test VM 1";
    made.ramMb = 64;
    made.vramMb = 32;

    Check(CreateVmFolder("bios_test_vm", made) &&
        fs::exists("bios_test_vm/vm.cfg") &&
        fs::exists("bios_test_vm/bios.cfg") &&
        fs::exists("bios_test_vm/DimoboxOS.dmb"),
        "CreateVmFolder writes vm.cfg, bios.cfg and a blank DimoboxOS.dmb");

    VmConfig loaded;

    Check(VmConfig::Load("bios_test_vm/vm.cfg", loaded) &&
        loaded.name == "Test VM 1" && loaded.ramMb == 64 && loaded.vramMb == 32,
        "vm.cfg round trip keeps the name, RAM and video memory");

    // OpenVm переходит в папку ВМ; после проверки возвращаемся обратно
    VmConfig opened;

    Check(OpenVm("bios_test_vm", opened) && opened.ramMb == 64 &&
        BiosSettings::IsDimoboxImage("DimoboxOS.dmb") &&
        fs::current_path().filename() == "bios_test_vm",
        "OpenVm makes the VM folder current and reads its settings");

    fs::current_path(original);

    Check(!OpenVm("bios_test_no_such_vm", opened),
        "OpenVm on a missing folder reports failure");

    // POST с 16 МБ RAM: проверяется последнее слово 16 МБ, страниц выделяется две
    Bus bus;

    bus.SetRamSize(16);

    PostResult post = RunBiosPost(bus);

    Check(post.finished && post.memoryOk && bus.extMemory.AllocatedPages() == 2,
        "POST with 16 MB RAM checks the top of 16 MB and passes");

    std::error_code ec;

    fs::remove_all("bios_test_vm", ec);
}



int RunBiosSetupTests()
{
    std::cout << "BIOS setup tests\n";

    failures = 0;

    MakeFiles();

    TestList();

    TestConfigFile();

    TestSetupKeys();

    TestRender();

    TestVmConfig();

    RemoveFiles();


    std::cout
        << (failures == 0 ? "All tests passed.\n" : "Tests FAILED.\n");

    return failures;
}
