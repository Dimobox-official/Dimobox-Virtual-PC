#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>
#include <iostream>
#include <fstream>

#include "CPU.h"
#include "Bus.h"
#include "BootLoader.h"
#include "BiosSetup.h"
#include "VmConfig.h"
#include "OSFormat.h"
#include "Shell.h"
#include <chrono>
#include <thread>

#define SDL_MAIN_HANDLED
#include <SDL2/SDL.h>
#include "SDLWindow.h"
#include "Display.h"
#include "FileSystemTest.h"
#include "ShellTest.h"
#include "ExecutableTest.h"
#include "CpuTest.h"
#include "AssemblerTest.h"
#include "SoundOutput.h"
#include "X86Test.h"
#include "BiosSetupTest.h"
#include "SamplePrograms.h"
#include "PcBootLogo.h"
#include "PcJitTest.h"
#include "PcMachine.h"
#include "PcBootHleTest.h"
#include "PcFrontend.h"
#include "PcDemo.h"
#include "PcTest.h"
#include "PcFuzz.h"
#include "PcIsoBuild.h"
#include "PcControlBar.h"
#include "DiskImage.h"
#include "PcDisk.h"
#include "PcVolume.h"
#include "PcHostControl.h"
#include "PcProfile.h"
#include "PcGuiFont.h"
#include "PcEmblem.h"
#include "Lang.h"
#include <atomic>
#include <filesystem>
#include <string>
#include <vector>

#pragma message("!!! DIMOboxCore.cpp COMPILED !!!")


int test_main_check = 123;

void TestSDL();


// файл настроек BIOS рядом с программой
static const char* BiosConfigFile = "bios.cfg";

// сколько показывать подсказку "Press DEL" после POST
static const int DelWindowMs = 2000;


bool CreateDiskImage()
{

    std::ifstream check(
        "DimoboxOS.dmb",
        std::ios::binary
    );


    bool needCreate = true;



    if (check.good())
    {

        check.seekg(
            0,
            std::ios::end
        );


        std::streamsize size =
            check.tellg();


        check.close();



        // Новый формат:
        // 6 байт заголовок + код

        if (size >= 10)
        {
            needCreate = false;
        }

    }




    if (!needCreate)
    {
        return true;
    }





    std::cout
        << "Creating DimoboxOS.dmb...\n";





    DimoHeader header;



    header.magic[0] = 'D';
    header.magic[1] = 'I';
    header.magic[2] = 'M';
    header.magic[3] = 'O';



    header.version = 1;




    unsigned char program[] =
    {
        0xFF
    };





    header.programSize =
        sizeof(program);







    std::ofstream file(
        "DimoboxOS.dmb",
        std::ios::binary
    );





    if (!file)
    {

        std::cout
            << "Cannot create disk!\n";


        return false;

    }







    file.write(
        reinterpret_cast<char*>(&header),
        sizeof(header)
    );





    file.write(
        reinterpret_cast<char*>(program),
        sizeof(program)
    );





    file.close();





    std::cout
        << "DimoboxOS.dmb created!\n";





    return true;

}



// Один кадр ввода: события окна и нажатые клавиши в список.
// false, если окно закрыто.
static bool PollKeys(
    SDLWindow& screen,
    std::vector<KeyEvent>& keys
)
{
    if (!screen.ProcessEvents())
    {
        return false;
    }

    KeyEvent key = screen.GetKey();

    while (key.code != KeyCode::None)
    {
        keys.push_back(key);

        key = screen.GetKey();
    }

    return true;
}



// Экран SETUP до выхода. Сохранение — только по S; Esc откатывает изменения.
static void RunSetup(
    BiosSettings& settings,
    SDLWindow& screen,
    Display& display,
    VGA& vga,
    const std::string& postLine,
    bool& open
)
{
    BiosSettings original = settings;

    SetupScreen setup(settings);

    while (open && !setup.Finished())
    {
        std::vector<KeyEvent> keys;

        open = PollKeys(screen, keys);

        for (KeyEvent key : keys)
        {
            setup.Handle(key);
        }

        setup.Render(vga, postLine);

        display.Draw(vga);

        SDL_Delay(10);
    }

    if (setup.SaveRequested())
    {
        if (!settings.Save(BiosConfigFile))
        {
            std::cout << "Cannot write " << BiosConfigFile << "\n";
        }
    }
    else
    {
        settings = original;
    }
}



// Аргументы командной строки в UTF-8 (Windows отдаёт main() строки в кодировке ANSI,
// и пути с русскими буквами — например «OneDrive\Документы» — ломаются)
// настройки PC-машины из vm.cfg
// папка ВМ из --vm (обои и другие файлы оболочки хранятся там)
static std::string gVmFolder;

static void PcFromVm(PcConfig& pc, const VmConfig& vm)
{
    pc.vmFolder = gVmFolder;
    pc.ramMb = vm.ramMb;
    pc.floppy = vm.floppy;
    pc.hdd = vm.hdd;
    pc.cdrom = vm.cdrom;
    pc.sharedFolder = vm.shared;
    pc.nic = vm.nic;
    pc.nic2 = vm.nic2;
    pc.vga = vm.vga;
    pc.bootFirst = vm.boot;
    pc.audio = vm.audio;
    pc.vramMb = vm.vramMb;
    pc.bootOrder = vm.bootOrder;
    pc.timeOffset = vm.timeOffset;
    pc.secureBoot = vm.secureBoot;
    pc.secureDb = vm.secureDb;
    pc.scsi = vm.scsi; pc.scsiImages = vm.scsiImages; pc.scsiCd = vm.scsiCd;
    pc.isaOnly = vm.isaOnly;
    pc.sataMode = vm.sataMode;
    pc.biosRom = vm.biosRom;
    pc.showLogo = vm.showLogo;
    pc.postDelayMs = (int)vm.logoMs;
    pc.numLock = vm.numLock;
    pc.crt = vm.crt;
    pc.cpuSse = vm.sse;
    pc.jit = vm.jit || vm.turbo;
    pc.turbo = vm.turbo;
    pc.fastMode = vm.fastMode;
    pc.bootHle = vm.bootHle;
    pc.ac97 = vm.ac97;
    pc.hwAccel = vm.hwAccel;
    pc.win9xLogoFix = vm.win9xLogoFix;
    pc.acpi = vm.acpi;
    pc.hpetEnabled = vm.hpetEnabled; pc.tscEnabled = vm.tscEnabled; pc.multiThread = vm.multiThread;
    pc.cpu64 = vm.x64;
    pc.pae = vm.pae;
    pc.ioapic = vm.ioapic;
    pc.cpuLimit = (int)vm.cpuLimit;
    pc.cpus = (int)vm.cpus;
    pc.firmware = vm.firmware;
    pc.uefiImage = vm.uefiImage;
    pc.sound = vm.sound;
    pc.voodoo = vm.voodoo;
    pc.hda = vm.hda;
    pc.usb = vm.usb;
    pc.touch = vm.touch;
    pc.modem = vm.modem;
    pc.network = vm.network;
    pc.networkMode = vm.networkMode; pc.dnsServer = vm.dnsServer; pc.hostForward = vm.hostForward;
    pc.forwardBind = vm.forwardBind; pc.tapAdapter = vm.tapAdapter;
    pc.logoImage = vm.logoImage;
    pc.guiWidth = vm.guiWidth;
    pc.guiHeight = vm.guiHeight;
    pc.textMode = vm.textMode;
}


static std::vector<std::string> Utf8Arguments(int argc, char* argv[])
{
    std::vector<std::string> result;

    int count = 0;
    LPWSTR* wide = CommandLineToArgvW(GetCommandLineW(), &count);

    if (!wide)
    {
        result.assign(argv, argv + argc);
        return result;
    }

    for (int i = 0; i < count; i++)
    {
        int bytes = WideCharToMultiByte(CP_UTF8, 0, wide[i], -1, nullptr, 0, nullptr, nullptr);
        std::string s(bytes > 0 ? (size_t)bytes - 1 : 0, '\0');

        if (bytes > 1)
        {
            WideCharToMultiByte(CP_UTF8, 0, wide[i], -1, s.data(), bytes, nullptr, nullptr);
        }

        result.push_back(s);
    }

    LocalFree(wide);

    return result;
}


static LONG WINAPI PcTestCrashTrace(EXCEPTION_POINTERS* info)
{
    uintptr_t base=(uintptr_t)GetModuleHandleW(nullptr);
#ifdef _WIN64
    uintptr_t ip=(uintptr_t)info->ContextRecord->Rip;
#else
    uintptr_t ip=(uintptr_t)info->ContextRecord->Eip;
#endif
    std::fprintf(stderr,"TEST CRASH code=%08lx RVA=%llx\n",info->ExceptionRecord->ExceptionCode,(unsigned long long)(ip-base));
    void* frames[32]; USHORT count=CaptureStackBackTrace(0,32,frames,nullptr);
    for(USHORT n=0;n<count;n++)std::fprintf(stderr,"frame %u address=%p RVA=%llx\n",n,frames[n],(unsigned long long)((uintptr_t)frames[n]-base));
    return EXCEPTION_EXECUTE_HANDLER;
}

int main(int argc, char* argv[])
{
    // дальше argv — строки UTF-8
    std::vector<std::string> utf8Args = Utf8Arguments(argc, argv);
    std::vector<char*> utf8Argv;

    for (std::string& s : utf8Args)
    {
        utf8Argv.push_back(s.data());
    }

    utf8Argv.push_back(nullptr);

    argc = (int)utf8Args.size();
    argv = utf8Argv.data();

    if (argc > 1 && std::string(argv[1]) == "--test-machine-settings")
    {
        extern int RunMachineSettingsTests();
        return RunMachineSettingsTests();
    }
    if (argc > 1 && std::string(argv[1]) == "--test-network-settings")
    {
        extern bool PcNetworkSettingsTest();
        return PcNetworkSettingsTest() ? 0 : 1;
    }
    if (argc > 1 && std::string(argv[1]) == "--test-fs")
    {
        return RunFileSystemTests();
    }

    if (argc > 2 && std::string(argv[1]) == "--font-sheet")
    {
        extern int SaveDesktopFontSheet(const std::string&);
        return SaveDesktopFontSheet(argv[2]);
    }

    if (argc > 1 && std::string(argv[1]) == "--test-desktop-app")
    {
        extern int RunDesktopAppTests(const std::string&);
        return RunDesktopAppTests(argc > 2 ? argv[2] : "");
    }

    if (argc > 1 && std::string(argv[1]) == "--test-shell")
    {
        return RunShellTests();
    }

    if (argc > 1 && std::string(argv[1]) == "--test-exe")
    {
        return RunExecutableTests();
    }

    if (argc > 1 && std::string(argv[1]) == "--test-cpu")
    {
        return RunCpuTests();
    }

    if (argc > 1 && std::string(argv[1]) == "--test-x86")
    {
        return RunX86Tests();
    }

    if (argc > 1 && std::string(argv[1]) == "--test-asm")
    {
        return RunAssemblerTests();
    }

    if (argc > 1 && std::string(argv[1]) == "--test-bios")
    {
        return RunBiosSetupTests();
    }

    if (argc > 1 && std::string(argv[1]) == "--install-samples")
    {
        return InstallSamplePrograms();
    }

    if (argc > 1 && std::string(argv[1]) == "--test-boot-hle") return TestBootHle();
    if (argc > 1 && std::string(argv[1]) == "--test-write-aliases") return TestWriteAliases();
    if (argc > 1 && std::string(argv[1]) == "--test-jit-startup") return PcJitStartupTest();
    if (argc > 1 && std::string(argv[1]) == "--test-pc")
    {
        std::setvbuf(stdout, nullptr, _IONBF, 0);
        SetUnhandledExceptionFilter(PcTestCrashTrace);
        return RunPcTests();
    }

    if (argc > 1 && std::string(argv[1]) == "--test-hv-mmio")
    {
        std::setvbuf(stdout, nullptr, _IONBF, 0);
        SetUnhandledExceptionFilter(PcTestCrashTrace);
        return RunHyperMmioTests();
    }

    if (argc > 1 && std::string(argv[1]) == "--bench-ddi-cache")
    {
        return RunDdiCacheBenchmark();
    }

    // интернет через NAT, как у гостя: ping, DNS 10.0.2.3, HTTP
    if (argc > 1 && std::string(argv[1]) == "--test-inet")
    {
        return PcNatInternetTest(argc > 2 ? argv[2] : "example.com") ? 0 : 1;
    }

    // --make-icons <папка>: dimobox.ico, PNG для Android, картинка 512x512
    if (argc > 2 && std::string(argv[1]) == "--make-icons")
    {
        return PcEmblem::WriteIcons(argv[2]) ? 0 : 1;
    }

    // --bake-fonts <файл.h>: шрифты GDI (оболочка, кириллица BIOS) в заголовок C++ для сборки без Windows (Android)
    if (argc > 2 && std::string(argv[1]) == "--bake-fonts")
    {
        FILE* f = nullptr;

        if (fopen_s(&f, argv[2], "wb") != 0 || !f)
        {
            return 1;
        }

        auto dump = [&](const char* name, const uint8_t* data, size_t n)
        {
            std::fprintf(f, "static const unsigned char %s[%zu] = {", name, n);

            for (size_t i = 0; i < n; i++)
            {
                std::fprintf(f, "%s%u,", i % 32 ? "" : "\n", data[i]);
            }

            std::fprintf(f, "\n};\n");
        };

        std::fprintf(f, "// generated: DimoboxCore.exe --bake-fonts\n#pragma once\n");

        for (int s = 0; s < 4; s++)
        {
            std::vector<uint8_t> g = PcGuiFont::Export((PcGuiFont::Style)s);
            std::string name = "kBakedGui" + std::to_string(s);

            dump(name.c_str(), g.data(), g.size());
        }

        std::vector<uint8_t> logo = PcBootLogo::ExportTexts();
        dump("kBakedLogo", logo.data(), logo.size());

        Lang::Override(1);

        for (int h : { 8, 14, 16 })
        {
            std::string name = "kBakedScreen" + std::to_string(h);

            dump(name.c_str(), Lang::ScreenFont(h), (size_t)256 * h);
        }

        std::fclose(f);
        return 0;
    }

    // --hv-check: доступна ли аппаратная виртуализация (Windows Hypervisor Platform)
    if (argc > 1 && std::string(argv[1]) == "--hv-check")
    {
        std::string why;
        bool ok = PcHyper::Available(&why);

        std::cout << (ok ? "VT-x: available" : "VT-x: not available (" + why + ")") << "\n";
        return ok ? 0 : 1;
    }

    // --profile-pc: где тратит время интерпретатор (для разработки)
    if (argc > 1 && std::string(argv[1]) == "--profile-pc")
    {
        ProfileRun([] { RunPcBenchmark(); });
        return 0;
    }

    // --dimo-gui-shot <образ .dmb> <файл.bmp>: рабочий стол DimoboxOS без окна
    if (argc > 3 && std::string(argv[1]) == "--dimo-gui-shot")
    {
        return SaveDimoGuiShot(argv[2], argv[3]);
    }

    if (argc > 2 && std::string(argv[1]) == "--pc-gui-shot")
    {
        return SavePcGuiShot(argv[2], argc > 3 ? argv[3] : "");
    }

    // --bar-shot <файл.bmp>: снимок панели управления окна машины
    if (argc > 2 && std::string(argv[1]) == "--bar-shot")
    {
        return SaveControlBarShot(argv[2]);
    }

    // --make-iso <папка> <файл.iso>: образ CD (ISO 9660 + Joliet) из папки
    if (argc > 3 && std::string(argv[1]) == "--make-iso")
    {
        std::string message;
        bool ok = BuildFolderIso(argv[2], argv[3], message);

        std::cout << message << "\n";
        return ok ? 0 : 1;
    }

    if (argc > 1 && std::string(argv[1]) == "--test-fuzz")
    {
        return RunCpuFuzz();
    }

    if (argc > 1 && std::string(argv[1]) == "--test-fuzz64")
    {
        return RunCpuFuzz64();
    }

    // --test-voodoo [папка]: 3dfx Voodoo — треугольники через регистры, снимки BMP
    if (argc > 1 && std::string(argv[1]) == "--test-voodoo")
    {
        return PcVoodooSelfTest(argc > 2 ? argv[2] : ".") == 0 ? 0 : 1;
    }

    // --test-jit-random [N]: JIT против интерпретатора на случайном 32-битном коде
    if (argc > 1 && std::string(argv[1]) == "--test-jit-random")
    {
        { int n = argc > 2 ? std::atoi(argv[2]) : 3000; int f = PcJitRandomTest(n, true); f += PcJit64RandomTest(n, true); f += PcJit16RandomTest(n, true); f += PcJitCompatRandomTest(n, true); return f == 0 ? 0 : 1; }
    }

    if (argc > 1 && std::string(argv[1]) == "--bench-pc")
    {
        return RunPcBenchmark();
    }

    if (argc > 2 && std::string(argv[1]) == "--make-pc-demo")
    {
        return CreatePcDemoFloppy(argv[2]) ? 0 : 1;
    }

    if (argc > 2 && std::string(argv[1]) == "--make-pc-demo-iso")
    {
        return CreatePcDemoIso(argv[2]) ? 0 : 1;
    }

    // --make-disk <файл.vhd|файл.img> <размер в МБ>
    if (argc > 3 && std::string(argv[1]) == "--make-disk")
    {
        if (!CreateDiskImage(argv[2], (uint32_t)std::stoul(argv[3])))
        {
            return 1;
        }

        // --make-disk <файл> <МБ> <mbr|gpt> [fat16|fat32|auto|ntfs|none]
        if (argc > 4)
        {
            PcDisk disk;

            std::string description;

            if (!disk.Open(argv[2], false) ||
                !PartitionDisk(disk, argv[4], argc > 5 ? argv[5] : "auto", description))
            {
                std::cout << "Partitioning failed\n";
                return 1;
            }

            std::cout << description << "\n";
        }

        return 0;
    }


    // --disk-write <образ> <путь> <файл>: записать файл на первый FAT-раздел образа (отладка)
    if (argc > 4 && std::string(argv[1]) == "--disk-write")
    {
        PcDisk disk;

        if (!disk.Open(argv[2], false))
        {
            std::cout << "Cannot open " << argv[2] << "\n";
            return 1;
        }

        auto volumes = OpenDiskVolumes(disk);
        std::ifstream in(argv[4], std::ios::binary);
        std::vector<uint8_t> data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());

        if (volumes.empty() || !volumes[0]->WriteFile(argv[3], data))
        {
            std::cout << "Cannot write " << argv[3] << "\n";
            return 1;
        }

        return 0;
    }

    // --disk-selftest <образ>: записать узор в разные места, закрыть, открыть снова и сверить (форматы дисков)
    if (argc > 2 && std::string(argv[1]) == "--disk-selftest")
    {
        uint64_t lbas[] = { 0, 2, 7, 126, 128, 1000, 4094, 4096, 65534, 65536, 100000, 204000 };
        uint64_t count = 0;

        {
            PcDisk disk;

            if (!disk.Open(argv[2], false))
            {
                std::cout << "Cannot open " << argv[2] << " " << disk.error << "\n";
                return 1;
            }

            count = disk.sectors;
            std::cout << "format " << (int)disk.format << " sectors " << disk.sectors << (disk.readOnly ? " read-only" : "") << "\n";

            for (uint64_t lba : lbas)
            {
                if (lba + 2 > count) continue;
                uint8_t buf[1024];
                for (int i = 0; i < 1024; i++) buf[i] = (uint8_t)(lba * 7 + i * 13);
                if (!disk.Write(lba, 2, buf)) { std::cout << "write failed at " << lba << "\n"; return 1; }
            }
        }

        PcDisk disk;

        if (!disk.Open(argv[2], false))
        {
            std::cout << "Cannot reopen\n";
            return 1;
        }

        int bad = 0;

        for (uint64_t lba : lbas)
        {
            if (lba + 2 > count) continue;
            uint8_t buf[1024];
            if (!disk.Read(lba, 2, buf)) { std::cout << "read failed at " << lba << "\n"; bad++; continue; }
            for (int i = 0; i < 1024; i++) if (buf[i] != (uint8_t)(lba * 7 + i * 13)) { bad++; std::cout << "mismatch at " << lba << "\n"; break; }
        }

        uint8_t z[512];
        bool zeroOk = count < 3000 || (disk.Read(3000, 1, z) && std::all_of(z, z + 512, [](uint8_t b) { return b == 0; }));
        std::cout << (bad == 0 && zeroOk ? "selftest OK" : "selftest FAILED") << "\n";
        return bad == 0 && zeroOk ? 0 : 1;
    }

    // --disk-read <образ> <путь> [файл]: список папки или файл с первого FAT-раздела образа (отладка)
    if (argc > 3 && std::string(argv[1]) == "--disk-read")
    {
        PcDisk disk;

        if (!disk.Open(argv[2], false))
        {
            std::cout << "Cannot open " << argv[2] << "\n";
            return 1;
        }

        auto volumes = OpenDiskVolumes(disk);

        if (volumes.empty())
        {
            uint8_t mbr[512] = {};

            disk.Read(0, 1, mbr);

            std::cout << "No FAT volume. Partitions (type, start, sectors):\n";

            for (int i = 0; i < 4; i++)
            {
                const uint8_t* p = mbr + 446 + i * 16;

                uint32_t start = p[8] | p[9] << 8 | p[10] << 16 | (uint32_t)p[11] << 24;

                std::cout << "  " << std::hex << (int)p[4] << std::dec << " " << start
                    << " " << (p[12] | p[13] << 8 | p[14] << 16 | (uint32_t)p[15] << 24) << "\n";

                uint8_t boot[512] = {};

                if (p[4] && disk.Read(start, 1, boot))
                {
                    std::cout << "  boot sector:";

                    for (int k = 0; k < 96; k++)
                    {
                        std::cout << (k % 32 ? " " : "\n    ") << std::hex << (int)boot[k] << std::dec;
                    }

                    std::cout << "\n    ... " << std::hex << (int)boot[510] << " " << (int)boot[511] << std::dec << "\n";
                }
            }

            return 1;
        }

        PcVolume& v = *volumes[0];
        std::vector<PcFileEntry> entries;

        if (v.IsDirectory(argv[3]) && v.List(argv[3], entries))
        {
            for (const PcFileEntry& e : entries)
            {
                std::cout << (e.directory ? "<DIR> " : "      ") << e.name << " " << e.size << "\n";
            }

            return 0;
        }

        std::vector<uint8_t> data;

        if (!v.ReadFile(argv[3], data))
        {
            std::cout << "Not found: " << argv[3] << "\n";
            return 1;
        }

        if (argc > 4)
        {
            std::ofstream(argv[4], std::ios::binary).write((const char*)data.data(), (std::streamsize)data.size());
        }
        else
        {
            std::cout.write((const char*)data.data(), (std::streamsize)data.size());
        }

        return 0;
    }


    // --vm <папка>: запуск виртуальной машины из её папки (vm.cfg, bios.cfg, образы)
    VmConfig vm;

    bool inVm = false;

    for (int i = 1; i + 1 < argc; i++)
    {
        if (std::string(argv[i]) == "--vm")
        {
            gVmFolder = argv[i + 1];

            if (!OpenVm(argv[i + 1], vm))
            {
                std::cout
                    << "VM folder not found: "
                    << argv[i + 1]
                    << "\n";

                return 1;
            }

            inVm = true;
        }
    }

    // --vm <папка> --pc-headless <папка вывода>: машина без окна, снимки экрана и журнал (отладка)
    for (int i = 1; i + 1 < argc; i++)
    {
        if (inVm && vm.IsPc() && std::string(argv[i]) == "--pc-headless")
        {
            PcConfig pc;

            PcFromVm(pc, vm);

            // --profile: выборки только пока в папке вывода есть файл profile, итог — в stdout
            bool profile = false;

            for (int k = 1; k < argc; k++)
            {
                profile = profile || std::string(argv[k]) == "--profile";
            }

            if (profile)
            {
                profileGate = false;
                ProfileRun([&] { RunPcHeadless(pc, argv[i + 1]); }, 40);
                return 0;
            }

            return RunPcHeadless(pc, argv[i + 1]);
        }
    }


    std::cout
        << "DimoboxCore starting...\n";


    SDLWindow screen;


    if (!screen.Init())
    {
        std::cout
            << "SDL failed\n";

        return 1;
    }



    if (inVm)
    {
        screen.SetTitle("DimoboxCore - " + vm.name);
    }


    // PC-режим (x86): machine=pc в vm.cfg или --pc [образ диска]
    bool pcMode = inVm && vm.IsPc();
    std::string pcImage;

    for (int i = 1; i < argc; i++)
    {
        if (std::string(argv[i]) == "--pc")
        {
            pcMode = true;

            if (i + 1 < argc && std::string(argv[i + 1]).rfind("--", 0) != 0)
            {
                pcImage = argv[i + 1];
            }
        }
    }

    if (pcMode)
    {
        PcConfig pc;

        pc.ramMb = inVm ? vm.ramMb : 64;

        if (inVm)
        {
            PcFromVm(pc, vm);
        }

        if (!pcImage.empty())
        {
            // .iso — CD, .vhd — жёсткий диск, образ до 2.88 МБ — дискета, больше — жёсткий диск
            std::error_code ec;

            std::filesystem::path imagePath(std::u8string(
                reinterpret_cast<const char8_t*>(pcImage.data()), pcImage.size()));

            auto size = std::filesystem::file_size(imagePath, ec);

            if (HasExtension(pcImage, ".iso"))
            {
                pc.cdrom = pcImage;
                pc.bootFirst = "cd";
            }
            else if (!HasExtension(pcImage, ".vhd") && !ec && size <= 2949120)
            {
                pc.floppy = pcImage;
                pc.bootFirst = "floppy";
            }
            else
            {
                pc.hdd = pcImage;
                pc.bootFirst = "hdd";
            }
        }


        int code = RunPcMachine(screen, pc, inVm ? vm.name : std::string("DimoboxCore"));

        screen.Shutdown();

        return code;
    }


    if (!CreateDiskImage())
    {
        return 1;
    }




    Bus bus;

    // DimoboxOS адресует не больше 512 МБ
    bus.SetRamSize(vm.ramMb > 512 ? 512 : vm.ramMb);

    // POST: серый текст на чёрном, как у BIOS материнских плат
    bus.vga.SetAttr(VGA::MakeAttr(7, 0));

    bus.vga.Clear();




    // подключаем устройства

    bus.keyboard.ConnectInterrupt(
        &bus.interrupt
    );


    bus.timer.ConnectInterrupt(
        &bus.interrupt
    );


    bus.timer.SetInterval(5);





    // звук открываем до POST: бип POST должен быть слышен
    SoundOutput sound;

    bus.audioAvailable = sound.Start(bus.sound);

    if (!bus.audioAvailable)
    {
        std::cout
            << "Sound: no audio device, running silent\n";
    }


    // BIOS POST: логотип и проверка 512 МБ RAM до загрузки ОС
    PostResult post = RunBiosPost(bus);

    bus.lastPost = post;

    std::string postLine = post.memoryOk
        ? "RAM " + std::to_string(vm.ramMb) + " MB: OK"
        : std::string("RAM check FAILED");

    std::cout
        << "BIOS POST: "
        << postLine
        << "\n";


    Display display(screen);

    VGA& vga = bus.vga;


    vga.SetCursor(0, 2);

    vga.SetAttr(VGA::MakeAttr(14, 0));

    vga.Print("Press DEL to enter SETUP");


    // окно Del: ждём нажатия, пока не истечёт время или не откроется SETUP
    BiosSettings settings;

    if (!settings.Load(BiosConfigFile))
    {
        settings = BiosSettings::Default();
    }

    bool open = true;

    bool wantSetup = false;

    auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(DelWindowMs);

    while (open && !wantSetup && std::chrono::steady_clock::now() < until)
    {
        std::vector<KeyEvent> keys;

        open = PollKeys(screen, keys);

        for (KeyEvent key : keys)
        {
            if (key.code == KeyCode::Delete)
            {
                wantSetup = true;
            }
        }

        display.Draw(vga);

        SDL_Delay(10);
    }


    // без загрузочного образа SETUP открывается сам
    if (open && (wantSetup || settings.FindBootable() < 0))
    {
        RunSetup(settings, screen, display, vga, postLine, open);
    }


    if (!open)
    {
        sound.Stop();

        screen.Shutdown();

        return 0;
    }


    int bootIndex = settings.FindBootable();

    if (bootIndex < 0)
    {
        std::cout
            << "No bootable device\n";

        sound.Stop();

        screen.Shutdown();

        return 1;
    }


    const std::string& bootPath = settings.entries[bootIndex].path;

    std::cout
        << "Boot device: "
        << bootPath
        << "\n";


    if (!bus.disk.Load(bootPath.c_str()))
    {

        std::cout
            << "Disk ERROR!\n";

        return 1;
    }



    std::cout
        << "Disk loaded!\n";


    // DimoFS: если области файлов нет - создаём её в образе
    if (bus.fs.Mount(bus.disk) != FsResult::Ok)
    {
        std::cout
            << "Filesystem mount failed!\n";

        return 1;
    }

    std::cout
        << "Filesystem mounted.\n";


    // встроенные примеры (ram.exe, tone.exe, functions.exe) — если их нет в ВМ
    InstallBuiltinSamples(bus.fs);


    std::cout
        << "Disk size: "
        << bus.disk.Size()
        << " bytes\n";



    BootLoader boot;


    if (!boot.LoadOS(bus))
    {

        std::cout
            << "Boot failed!\n";

        return 1;

    }


    // оболочка — прежние зелёные цвета DimoboxCore
    vga.ResetAttr();

    vga.Clear();


    // Запуск Shell (рисует в VGA, Display показывает VGA в SDL-окне)

    bus.shell.Start(
        bus
    );


    CPU& cpu = bus.cpu;


    std::thread cpuThread(
        [&]()
        {
            cpu.Execute(bus);
        }
    );



    // Главный цикл: SDL событие -> клавиатура -> IRQ 1 -> CPU -> Shell.
    // Shell вызывается только из CPU (по IRQ), не напрямую отсюда.

    // менеджер ВМ может выключить машину (диск при этом сохраняется)
    std::atomic<bool> powerOff{ false };

    PcHostControl control;

    control.Start([&](int command)
        {
            if (command == PcHostControl::PowerOff)
            {
                powerOff = true;
            }
        });

    while (!powerOff && screen.ProcessEvents())
    {

        // графическая оболочка (команда gui): ввод и кадр — у неё
        if (PumpDimoGui(screen, bus.guiLink))
        {
            SDL_Delay(10);
            continue;
        }

        KeyEvent key = screen.GetKey();

        while (key.code != KeyCode::None)
        {

            bus.keyboard.Press(
                key
            );

            key = screen.GetKey();

        }


        display.Draw(
            bus.vga
        );


        SDL_Delay(10);

    }



    bus.guiLink.quit = true;

    cpu.Stop();

    cpuThread.join();

    // образ диска пишется на хост: файлы ОС и примеры остаются в ВМ после выхода
    if (!bus.disk.Save())
    {
        std::cout
            << "Cannot save the disk image!\n";
    }



    std::cout
        << "CPU finished\n";


    std::cout
        << "EAX = "
        << cpu.EAX
        << std::endl;



    std::cout
        << "Timer ticks = "
        << bus.timer.GetTicks()
        << std::endl;




    sound.Stop();

    screen.Shutdown();


    return 0;

}
