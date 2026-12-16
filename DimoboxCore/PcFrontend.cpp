#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <commdlg.h>
#include <shellapi.h>
#include <shlobj.h>
#include <dwmapi.h>

#pragma comment(lib, "dwmapi.lib")

#include "PcFrontend.h"
#include "PcMachine.h"
#include "PcFont.h"
#include "SDLWindow.h"
#include "SoundDevice.h"
#include "SoundOutput.h"
#include "PcHostControl.h"
#include "VmConfig.h"
#include "PcControlBar.h"
#include "PcIsoBuild.h"
#include "Lang.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

#include <dbghelp.h>
#include <csignal>
#include <exception>
#pragma comment(lib, "dbghelp.lib")

namespace
{
    // падение машины без окна: код, адрес и стек (имена функций — если рядом лежит .pdb) в crash.txt папки вывода
    std::wstring crashPath;

    void WriteCrash(const char* what, EXCEPTION_POINTERS* info)
    {
        FILE* f = _wfopen(crashPath.c_str(), L"w");

        if (!f)
        {
            return;
        }

        HMODULE exe = GetModuleHandleW(NULL);
        std::fprintf(f, "%s\nexe base %p\n", what, (void*)exe);

        void* frames[48] = {};
        USHORT count = 0;

        if (info)
        {
            std::fprintf(f, "code %08lX at %p (rva %llX)\n", info->ExceptionRecord->ExceptionCode, info->ExceptionRecord->ExceptionAddress,
                (unsigned long long)((uintptr_t)info->ExceptionRecord->ExceptionAddress - (uintptr_t)exe));

            if (info->ExceptionRecord->NumberParameters >= 2)
            {
                std::fprintf(f, "param %llX %llX\n", (unsigned long long)info->ExceptionRecord->ExceptionInformation[0],
                    (unsigned long long)info->ExceptionRecord->ExceptionInformation[1]);
            }

            // стек от места исключения: StackWalk64 по контексту
            CONTEXT ctx = *info->ContextRecord;
            STACKFRAME64 sf = {};
#ifdef _M_X64
            sf.AddrPC.Offset = ctx.Rip;
            sf.AddrFrame.Offset = ctx.Rbp;
            sf.AddrStack.Offset = ctx.Rsp;
            const DWORD machine = IMAGE_FILE_MACHINE_AMD64;
#else
            // 32-битная сборка для старых Windows
            sf.AddrPC.Offset = ctx.Eip;
            sf.AddrFrame.Offset = ctx.Ebp;
            sf.AddrStack.Offset = ctx.Esp;
            const DWORD machine = IMAGE_FILE_MACHINE_I386;
#endif
            sf.AddrPC.Mode = AddrModeFlat;
            sf.AddrFrame.Mode = AddrModeFlat;
            sf.AddrStack.Mode = AddrModeFlat;

            SymInitialize(GetCurrentProcess(), NULL, TRUE);

            while (count < 48 && StackWalk64(machine, GetCurrentProcess(), GetCurrentThread(), &sf, &ctx, NULL,
                SymFunctionTableAccess64, SymGetModuleBase64, NULL) && sf.AddrPC.Offset)
            {
                frames[count++] = (void*)sf.AddrPC.Offset;
            }
        }
        else
        {
            SymInitialize(GetCurrentProcess(), NULL, TRUE);
            count = CaptureStackBackTrace(0, 48, frames, NULL);
        }

        for (USHORT i = 0; i < count; i++)
        {
            alignas(SYMBOL_INFO) char buffer[sizeof(SYMBOL_INFO) + 256] = {};
            SYMBOL_INFO* sym = (SYMBOL_INFO*)buffer;
            sym->SizeOfStruct = sizeof(SYMBOL_INFO);
            sym->MaxNameLen = 255;
            DWORD64 disp = 0;
            IMAGEHLP_LINE64 line = { sizeof(line) };
            DWORD lineDisp = 0;
            HMODULE mod = NULL;
            GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)frames[i], &mod);
            wchar_t modName[MAX_PATH] = L"?";
            GetModuleFileNameW(mod, modName, MAX_PATH);
            const wchar_t* shortName = wcsrchr(modName, L'\\') ? wcsrchr(modName, L'\\') + 1 : modName;

            std::fprintf(f, "%2u %p %ls+%llX", i, frames[i], shortName, (unsigned long long)((uintptr_t)frames[i] - (uintptr_t)mod));

            if (SymFromAddr(GetCurrentProcess(), (DWORD64)frames[i], &disp, sym))
            {
                std::fprintf(f, " %s+%llX", sym->Name, (unsigned long long)disp);
            }

            if (SymGetLineFromAddr64(GetCurrentProcess(), (DWORD64)frames[i], &lineDisp, &line))
            {
                std::fprintf(f, " (%s:%lu)", line.FileName, line.LineNumber);
            }

            std::fprintf(f, "\n");
        }

        std::fclose(f);
    }

    LONG WINAPI CrashFilter(EXCEPTION_POINTERS* info)
    {
        WriteCrash("unhandled exception", info);
        return EXCEPTION_CONTINUE_SEARCH;
    }
}


void InstallCrashReport(const std::wstring& path)
{
    crashPath = path;
    SetUnhandledExceptionFilter(CrashFilter);
    std::set_terminate([] { WriteCrash("std::terminate", nullptr); std::abort(); });
    signal(SIGABRT, [](int) { WriteCrash("abort", nullptr); });
}


// точность Sleep(1) на Windows: системный таймер 1 мс на время работы машины
#include <timeapi.h>
#pragma comment(lib, "winmm.lib")
#pragma comment(lib, "comdlg32.lib")

#pragma comment(lib, "winmm.lib")


namespace
{


    // SDL (USB HID) -> скан-код набора 1; extended — нужен префикс E0
    bool MapScancode(SDL_Scancode s, uint8_t& code, bool& extended)
    {
        extended = false;

        if (s >= SDL_SCANCODE_A && s <= SDL_SCANCODE_Z)
        {
            static const uint8_t letters[26] =
            {
                0x1E, 0x30, 0x2E, 0x20, 0x12, 0x21, 0x22, 0x23, 0x17, 0x24, 0x25, 0x26, 0x32,
                0x31, 0x18, 0x19, 0x10, 0x13, 0x1F, 0x14, 0x16, 0x2F, 0x11, 0x2D, 0x15, 0x2C
            };

            code = letters[s - SDL_SCANCODE_A];
            return true;
        }

        if (s >= SDL_SCANCODE_1 && s <= SDL_SCANCODE_0)
        {
            code = (uint8_t)(0x02 + (s - SDL_SCANCODE_1));
            return true;
        }

        if (s >= SDL_SCANCODE_F1 && s <= SDL_SCANCODE_F10)
        {
            code = (uint8_t)(0x3B + (s - SDL_SCANCODE_F1));
            return true;
        }

        switch (s)
        {
        case SDL_SCANCODE_RETURN: code = 0x1C; return true;
        case SDL_SCANCODE_ESCAPE: code = 0x01; return true;
        case SDL_SCANCODE_BACKSPACE: code = 0x0E; return true;
        case SDL_SCANCODE_TAB: code = 0x0F; return true;
        case SDL_SCANCODE_SPACE: code = 0x39; return true;
        case SDL_SCANCODE_MINUS: code = 0x0C; return true;
        case SDL_SCANCODE_EQUALS: code = 0x0D; return true;
        case SDL_SCANCODE_LEFTBRACKET: code = 0x1A; return true;
        case SDL_SCANCODE_RIGHTBRACKET: code = 0x1B; return true;
        case SDL_SCANCODE_BACKSLASH: code = 0x2B; return true;
        case SDL_SCANCODE_NONUSHASH: code = 0x2B; return true;
        case SDL_SCANCODE_SEMICOLON: code = 0x27; return true;
        case SDL_SCANCODE_APOSTROPHE: code = 0x28; return true;
        case SDL_SCANCODE_GRAVE: code = 0x29; return true;
        case SDL_SCANCODE_COMMA: code = 0x33; return true;
        case SDL_SCANCODE_PERIOD: code = 0x34; return true;
        case SDL_SCANCODE_SLASH: code = 0x35; return true;
        case SDL_SCANCODE_CAPSLOCK: code = 0x3A; return true;
        case SDL_SCANCODE_F11: code = 0x57; return true;
        case SDL_SCANCODE_F12: code = 0x58; return true;
        case SDL_SCANCODE_PRINTSCREEN: code = 0x37; extended = true; return true;
        case SDL_SCANCODE_SCROLLLOCK: code = 0x46; return true;
        case SDL_SCANCODE_INSERT: code = 0x52; extended = true; return true;
        case SDL_SCANCODE_HOME: code = 0x47; extended = true; return true;
        case SDL_SCANCODE_PAGEUP: code = 0x49; extended = true; return true;
        case SDL_SCANCODE_DELETE: code = 0x53; extended = true; return true;
        case SDL_SCANCODE_END: code = 0x4F; extended = true; return true;
        case SDL_SCANCODE_PAGEDOWN: code = 0x51; extended = true; return true;
        case SDL_SCANCODE_RIGHT: code = 0x4D; extended = true; return true;
        case SDL_SCANCODE_LEFT: code = 0x4B; extended = true; return true;
        case SDL_SCANCODE_DOWN: code = 0x50; extended = true; return true;
        case SDL_SCANCODE_UP: code = 0x48; extended = true; return true;
        case SDL_SCANCODE_NUMLOCKCLEAR: code = 0x45; return true;
        case SDL_SCANCODE_KP_DIVIDE: code = 0x35; extended = true; return true;
        case SDL_SCANCODE_KP_MULTIPLY: code = 0x37; return true;
        case SDL_SCANCODE_KP_MINUS: code = 0x4A; return true;
        case SDL_SCANCODE_KP_PLUS: code = 0x4E; return true;
        case SDL_SCANCODE_KP_ENTER: code = 0x1C; extended = true; return true;
        case SDL_SCANCODE_KP_1: code = 0x4F; return true;
        case SDL_SCANCODE_KP_2: code = 0x50; return true;
        case SDL_SCANCODE_KP_3: code = 0x51; return true;
        case SDL_SCANCODE_KP_4: code = 0x4B; return true;
        case SDL_SCANCODE_KP_5: code = 0x4C; return true;
        case SDL_SCANCODE_KP_6: code = 0x4D; return true;
        case SDL_SCANCODE_KP_7: code = 0x47; return true;
        case SDL_SCANCODE_KP_8: code = 0x48; return true;
        case SDL_SCANCODE_KP_9: code = 0x49; return true;
        case SDL_SCANCODE_KP_0: code = 0x52; return true;
        case SDL_SCANCODE_KP_PERIOD: code = 0x53; return true;
        case SDL_SCANCODE_NONUSBACKSLASH: code = 0x56; return true;
        case SDL_SCANCODE_APPLICATION: code = 0x5D; extended = true; return true;
        case SDL_SCANCODE_LCTRL: code = 0x1D; return true;
        case SDL_SCANCODE_LSHIFT: code = 0x2A; return true;
        case SDL_SCANCODE_LALT: code = 0x38; return true;
        case SDL_SCANCODE_LGUI: code = 0x5B; extended = true; return true;
        case SDL_SCANCODE_RCTRL: code = 0x1D; extended = true; return true;
        case SDL_SCANCODE_RSHIFT: code = 0x36; return true;
        case SDL_SCANCODE_RALT: code = 0x38; extended = true; return true;
        case SDL_SCANCODE_RGUI: code = 0x5C; extended = true; return true;
        default: return false;
        }
    }


    int TranslateKey(const SDLWindow::RawKey& key, uint8_t* out)
    {
        // Pause: только последовательность нажатия
        if (key.scancode == SDL_SCANCODE_PAUSE)
        {
            if (!key.down)
            {
                return 0;
            }

            const uint8_t pause[6] = { 0xE1, 0x1D, 0x45, 0xE1, 0x9D, 0xC5 };

            for (int i = 0; i < 6; i++)
            {
                out[i] = pause[i];
            }

            return 6;
        }

        uint8_t code;
        bool extended;

        // Ctrl+Alt+Del хост забирает себе: в гостя он уходит как Ctrl+Alt+End
        if (key.scancode == SDL_SCANCODE_END && key.ctrl && key.alt)
        {
            code = 0x53;
            extended = true;
        }
        else if (!MapScancode(key.scancode, code, extended))
        {
            return 0;
        }

        int n = 0;

        if (extended)
        {
            out[n++] = 0xE0;
        }

        out[n++] = key.down ? code : (uint8_t)(code | 0x80);

        return n;
    }



}






// ============================================================
// Строка управления внизу окна ВМ (появляется, когда указатель у нижнего края)
// ============================================================

namespace
{
    std::wstring Wide(const std::string& s)
    {
        int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
        std::wstring w(n > 0 ? n - 1 : 0, L'\0');

        if (n > 1)
        {
            MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, w.data(), n);
        }

        return w;
    }

    std::string Utf8(const std::wstring& w)
    {
        int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
        std::string s(n > 0 ? n - 1 : 0, '\0');

        if (n > 1)
        {
            WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, s.data(), n, nullptr, nullptr);
        }

        return s;
    }

    // имя файла без папки, не длиннее max символов (только ASCII — шрифт строки CP437)
    std::string ShortName(const std::string& path, size_t max)
    {
        size_t slash = path.find_last_of("\\/");
        std::string name = slash == std::string::npos ? path : path.substr(slash + 1);
        std::string out;

        for (unsigned char c : name)
        {
            out += (c >= 32 && c < 127) ? (char)c : '?';

            // UTF-8: один знак вопроса на символ
            if (c >= 0xC0)
            {
                continue;
            }
        }

        if (out.size() > max)
        {
            out = out.substr(0, max - 2) + "..";
        }

        return out;
    }

    // диалог выбора файла; пустая строка — отмена
    std::string PickFile(void* owner, const wchar_t* filter, const wchar_t* title)
    {
        wchar_t path[MAX_PATH] = {};

        OPENFILENAMEW ofn = {};

        ofn.lStructSize = sizeof(ofn);
        ofn.hwndOwner = (HWND)owner;
        ofn.lpstrFilter = filter;
        ofn.lpstrFile = path;
        ofn.nMaxFile = MAX_PATH;
        ofn.lpstrTitle = title;
        ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;

        return GetOpenFileNameW(&ofn) ? Utf8(path) : std::string();
    }

    // меню у указателя; 0 — ничего не выбрано
    int PopupMenu(void* owner, const std::vector<std::pair<int, std::wstring>>& entries)
    {
        HMENU menu = CreatePopupMenu();

        for (const auto& e : entries)
        {
            if (e.first == 0)
            {
                AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
            }
            else
            {
                AppendMenuW(menu, MF_STRING, (UINT_PTR)e.first, e.second.c_str());
            }
        }

        POINT p;
        GetCursorPos(&p);

        int chosen = (int)TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_BOTTOMALIGN, p.x, p.y, 0, (HWND)owner, nullptr);

        DestroyMenu(menu);

        return chosen;
    }


    // папка компьютера (диалог выбора папки)
    std::string PickFolder(void* owner, const wchar_t* title)
    {
        BROWSEINFOW info = {};
        wchar_t name[MAX_PATH] = {};

        info.hwndOwner = (HWND)owner;
        info.pszDisplayName = name;
        info.lpszTitle = title;
        info.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;

        std::string result;

        if (PIDLIST_ABSOLUTE list = SHBrowseForFolderW(&info))
        {
            wchar_t path[MAX_PATH] = {};

            if (SHGetPathFromIDListW(list, path))
            {
                result = Utf8(path);
            }

            CoTaskMemFree(list);
        }

        return result;
    }
}


int RunPcMachine(
    SDLWindow& screen,
    const PcConfig& config,
    const std::string& title
)
{
    timeBeginPeriod(1);

    // тёмная рамка окна (Windows 10 1809+ / 11), как у VMware Workstation; закреплённая панель — сразу, до первого
    // кадра: окно подгоняется под кадр вместе с ней
    if (HWND hwnd = (HWND)screen.NativeHandle())
    {
        BOOL dark = TRUE;

        if (FAILED(DwmSetWindowAttribute(hwnd, 20, &dark, sizeof(dark))))
        {
            DwmSetWindowAttribute(hwnd, 19, &dark, sizeof(dark));
        }

        COLORREF caption = RGB(0x16, 0x1B, 0x26);
        DwmSetWindowAttribute(hwnd, 35, &caption, sizeof(caption));        // цвет заголовка (Windows 11)
    }

    screen.SetDock(PcControlBar::Height);

    // строки CRT из настроек ВМ
    bool crtLines = config.crt;
    screen.SetCrtLines(crtLines);

    // машина большая (видеопамять, буферы дисков) — в куче, не на стеке
    std::unique_ptr<PcMachine> owner = std::make_unique<PcMachine>(config);

    PcMachine& machine = *owner;

    // Sound Blaster 16 + AdLib и Intel HD Audio — в один поток звука (объявлено раньше потока: живёт дольше него)
    struct AudioMix : AudioSource
    {
        AudioSource* first = nullptr;
        AudioSource* second = nullptr;
        AudioSource* third = nullptr;

        void Mix(short* samples, int count, int rate) override
        {
            if (first)
            {
                first->Mix(samples, count, rate);
            }

            if (second)
            {
                second->Mix(samples, count, rate);
            }

            if (third)
            {
                third->Mix(samples, count, rate);
            }
        }
    } mix;

    mix.first = config.sound ? &machine.sb16 : nullptr;
    mix.second = config.hda ? &machine.hda : nullptr;
    mix.third = config.ac97 ? &machine.ac97 : nullptr;

    SoundDevice speaker;
    SoundOutput sound;

    if (config.audio && sound.Start(speaker))
    {
        machine.speaker = &speaker;

        if (mix.first || mix.second || mix.third)
        {
            speaker.source = &mix;
        }
    }

    screen.SetRawKeyboard(true);
    screen.FitWindow43();

    std::atomic<bool> running{ true };

    // быстрый старт: приостановка прошлого сеанса (снимок без копий дисков, папка snapshots\suspend) с тем же
    // отпечатком (vm.cfg) — продолжить с неё; она одноразовая — после загрузки удаляется (диск дальше меняется)
    // отпечаток для быстрого старта: настройки и состояние файла диска (снимок не хранит копию диска —
    // если диск меняли вне этой машины, восстанавливать память поверх него нельзя)
    auto suspendPrint = [&machine]()
    {
        std::ifstream f("vm.cfg", std::ios::binary);
        std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        std::error_code ec;

        auto addDisk = [&](const std::string& path, const std::string& label)
        {
            if (path.empty()) return true;
            std::filesystem::path disk = std::filesystem::u8path(path);
            auto size = std::filesystem::file_size(disk, ec);
            if (ec) return false;
            auto time = std::filesystem::last_write_time(disk, ec).time_since_epoch().count();
            if (ec) return false;

            text += "|" + label + " " + std::to_string((unsigned long long)size) + " " + std::to_string((long long)time);
            return true;
        };
        if (!addDisk(machine.config.hdd, "disk")) return std::string{};
        if (machine.config.scsi)
        {
            for (size_t i = 0; i < machine.config.scsiImages.size(); ++i)
                if (!addDisk(machine.config.scsiImages[i], "scsi" + std::to_string(i))) return std::string{};
        }

        return text;
    };

    bool resumePending = false;
    {
        std::error_code ec;
        std::ifstream print("snapshots/suspend/print.txt", std::ios::binary);
        std::string saved((std::istreambuf_iterator<char>(print)), std::istreambuf_iterator<char>());
        print.close();

        // Загружать автоматически можно только память. Присутствие образа
        // диска означало бы безусловный откат данных к полному снимку.
        bool memoryOnly = !saved.empty() && saved == suspendPrint() &&
            std::filesystem::is_regular_file(L"snapshots/suspend/state.bin", ec);
        if (memoryOnly)
        {
            for (std::filesystem::directory_iterator it(L"snapshots/suspend", ec), end;
                 !ec && it != end; it.increment(ec))
            {
                auto name = it->path().filename();
                if (name != L"state.bin" && name != L"print.txt") memoryOnly = false;
            }
            if (memoryOnly && !ec)
                std::filesystem::rename(L"snapshots/suspend/print.txt", L"snapshots/suspend/resuming", ec);
        }
        if (memoryOnly && !ec)
        {
            machine.snapshotDir = "snapshots/suspend";
            machine.snapshotResult = 0;
            machine.snapshotCommand = 2;
            resumePending = true;
        }
        else
        {
            std::filesystem::remove_all(L"snapshots/suspend", ec);
        }
    }

    // До первого среза процессора команда восстановления уже должна быть видна.
    std::thread worker([&]()
        {
            machine.ThreadMain(running);
        });

    // команды от менеджера ВМ
    std::atomic<bool> powerOff{ false };

    PcHostControl control;

    control.Start([&](int command)
        {
            switch (command)
            {
            case PcHostControl::PowerOff:
                powerOff = true;
                break;

            case PcHostControl::Reset:
                machine.RequestReset();
                break;

            case PcHostControl::Pause:
                machine.paused = !machine.paused;
                break;

            case PcHostControl::Shutdown:
                // кнопка питания ACPI: Windows выключается сама
                machine.acpiPm.powerButtonRequest = true;
                break;

            default:
            {
                // менеджер сменил дискету или CD в vm.cfg
                VmConfig cfg;

                if (VmConfig::Load("vm.cfg", cfg))
                {
                    machine.ChangeMedia(cfg.floppy, cfg.cdrom);
                }

                break;
            }
            }
        });

    std::vector<uint32_t> pixels((size_t)PcMaxFrameWidth * PcMaxFrameHeight);

    // строка управления: носители и переключатели в реальном времени
    PcControlBar bar;

    // активность дисков для индикаторов панели
    uint32_t lastHddIo = 0;
    uint32_t lastCdIo = 0;
    uint32_t hddBusyUntil = 0;
    uint32_t cdBusyUntil = 0;
    int folderCd = 0;

    std::string currentCd = config.cdrom;
    std::string currentFloppy = config.floppy;

    bool takeScreenshot = false;
    bool toggleFull = false;

    // снимки: папки snapshots\<дата> в папке ВМ; ждём, пока поток машины выполнит запрос
    int snapshotWaiting = 0;
    std::string snapshotName;

    // новые носители: машине и в vm.cfg (менеджер увидит)
    auto setMedia = [&]()
    {
        machine.ChangeMedia(currentFloppy, currentCd);

        VmConfig cfg;

        if (VmConfig::Load("vm.cfg", cfg))
        {
            cfg.floppy = currentFloppy;
            cfg.cdrom = currentCd;
            cfg.Save("vm.cfg");
        }
    };

    auto toggleCrt = [&]()
    {
        crtLines = !crtLines;
        screen.SetCrtLines(crtLines);

        VmConfig cfg;

        if (VmConfig::Load("vm.cfg", cfg))
        {
            cfg.crt = crtLines;
            cfg.Save("vm.cfg");
        }
    };

    screen.onUiClick = [&](int, int, int button)
    {
        (void)button;

        int wx = 0;
        int wy = 0;
        int ow = 0;
        int oh = 0;

        screen.OutputSize(ow, oh);

        if (bar.Shown() < 8 || !screen.WindowPointer(wx, wy) || wy < oh - bar.Shown())
        {
            return false;
        }

        void* owner = screen.NativeHandle();

        // папка компьютера -> образ CD -> в привод (передача файлов в машину на ходу)
        auto insertFolderCd = [&]()
        {
            std::string folder = PickFolder(owner, Lang::TrW(L"Folder to insert as CD"));

            if (folder.empty())
            {
                return;
            }

            folderCd = (folderCd + 1) % 2;

            std::string iso = Utf8((std::filesystem::current_path() / (L"folder-cd-" + std::to_wstring(folderCd) + L".iso")).wstring());
            std::string message;

            if (BuildFolderIso(folder, iso, message))
            {
                currentCd = iso;
                setMedia();
            }
            else
            {
                MessageBoxW((HWND)owner, Wide(message).c_str(), L"CD", MB_OK | MB_ICONWARNING);
            }
        };

        switch (bar.Hit(wx, wy))
        {
        case PcControlBar::Shared:
        {
            std::vector<std::pair<int, std::wstring>> entries;

            if (machine.sharedReady)
            {
                entries.push_back({ 1, Lang::TrW(L"Open the shared folder on this computer") });
                entries.push_back({ 2, Lang::TrW(L"Copy changes from the machine now") });
                entries.push_back({ 0, L"" });
            }

            entries.push_back({ 4, Lang::TrW(L"Insert a folder of this computer as CD (right now)...") });
            entries.push_back({ 3, Lang::TrW(L"Choose the shared folder (disk D:, after restart)...") });

            if (machine.sharedReady)
            {
                entries.push_back({ 5, Lang::TrW(L"Disconnect the shared folder (after restart)") });
            }

            int c = PopupMenu(owner, entries);

            if (c == 1)
            {
                ShellExecuteW((HWND)owner, L"open", Wide(config.sharedFolder).c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            }
            else if (c == 2)
            {
                machine.sharedSyncRequest = true;
            }
            else if (c == 3 || c == 5)
            {
                std::string folder = c == 3 ? PickFolder(owner, Lang::TrW(L"Shared folder")) : std::string();

                if (c == 5 || !folder.empty())
                {
                    VmConfig cfg;

                    if (VmConfig::Load("vm.cfg", cfg))
                    {
                        cfg.shared = folder;
                        cfg.Save("vm.cfg");
                    }

                    MessageBoxW((HWND)owner, Lang::TrW(L"The shared folder changes after the machine is restarted (Power off, then Start)."),
                        Lang::TrW(L"Shared folder"), MB_OK | MB_ICONINFORMATION);
                }
            }
            else if (c == 4)
            {
                insertFolderCd();
            }

            break;
        }

        case PcControlBar::CtrlAltDel:
        {
            const uint8_t keys[] = { 0x1D, 0x38, 0xE0, 0x53, 0xE0, 0xD3, 0xB8, 0x9D };

            machine.PressKeys(keys, (int)sizeof(keys));
            break;
        }

        case PcControlBar::Power:
            if (MessageBoxW((HWND)owner, Lang::TrW(L"Press the power button? The guest OS shuts down normally (ACPI)."),
                Lang::TrW(L"Power button"), MB_YESNO | MB_ICONQUESTION) == IDYES)
            {
                machine.acpiPm.powerButtonRequest = true;
            }
            break;

        case PcControlBar::Cd:
        {
            int c = PopupMenu(owner, { { 1, Lang::TrW(L"Insert CD/DVD image (.iso)...") },
                { 3, Lang::TrW(L"Insert a folder of this computer as CD...") }, { 2, Lang::TrW(L"Eject") } });

            if (c == 3)
            {
                insertFolderCd();
            }
            else if (c == 1)
            {
                std::string path = PickFile(owner, L"CD/DVD images (*.iso;*.bin)\0*.iso;*.bin\0All files\0*.*\0", L"CD/DVD image");

                if (!path.empty())
                {
                    currentCd = path;
                    setMedia();
                }
            }
            else if (c == 2)
            {
                currentCd.clear();
                setMedia();
            }

            break;
        }

        case PcControlBar::Floppy:
        {
            int c = PopupMenu(owner, { { 1, Lang::TrW(L"Insert floppy image...") }, { 2, Lang::TrW(L"Eject") } });

            if (c == 1)
            {
                std::string path = PickFile(owner, L"Floppy images (*.img;*.ima;*.vfd)\0*.img;*.ima;*.vfd\0All files\0*.*\0", L"Floppy image");

                if (!path.empty())
                {
                    currentFloppy = path;
                    setMedia();
                }
            }
            else if (c == 2)
            {
                currentFloppy.clear();
                setMedia();
            }

            break;
        }

        case PcControlBar::Hdd:
            MessageBoxW((HWND)owner, Wide("Hard disk C: " + (config.hdd.empty() ? std::string("not attached") : config.hdd) +
                "\n\nThe hard disk is changed in DimoboxManager -> Settings -> Storage (machine powered off).").c_str(),
                L"Hard disk", MB_OK | MB_ICONINFORMATION);
            break;

        case PcControlBar::Sound:
            speaker.muted = !speaker.muted;
            break;

        case PcControlBar::Net:
            machine.net.cable = !machine.net.cable;
            machine.net2.cable = machine.net.cable.load();
            break;

        case PcControlBar::Pause:
            machine.paused = !machine.paused;
            break;

        case PcControlBar::Reset:
            if (MessageBoxW((HWND)owner, L"Reset the virtual machine? Unsaved data in the guest will be lost.", L"Reset",
                MB_YESNO | MB_ICONQUESTION) == IDYES)
            {
                machine.RequestReset();
            }
            break;

        case PcControlBar::Shot:
            takeScreenshot = true;
            break;

        case PcControlBar::Snapshot:
        {
            if (snapshotWaiting)
            {
                break;
            }

            // список снимков: новые сверху
            std::vector<std::filesystem::path> list;
            std::error_code ec;

            for (const auto& e : std::filesystem::directory_iterator(L"snapshots", ec))
            {
                if (e.is_directory() && std::filesystem::exists(e.path() / L"state.bin", ec))
                {
                    list.push_back(e.path());
                }
            }

            std::sort(list.rbegin(), list.rend());

            if (list.size() > 20)
            {
                list.resize(20);
            }

            std::vector<std::pair<int, std::wstring>> entries = { { 1, L"Take snapshot" } };

            if (!list.empty())
            {
                entries.push_back({ 0, L"" });

                for (size_t i = 0; i < list.size(); i++)
                {
                    entries.push_back({ (int)(100 + i), L"Restore " + list[i].filename().wstring() });
                }

                entries.push_back({ 0, L"" });
                entries.push_back({ 2, L"Open snapshots folder" });
            }

            int c = PopupMenu(owner, entries);

            if (c == 1)
            {
                std::time_t now = std::time(nullptr);
                std::tm local = {};
                char name[64];

                localtime_s(&local, &now);
                std::strftime(name, sizeof(name), "%Y-%m-%d %H-%M-%S", &local);

                std::filesystem::create_directories(L"snapshots", ec);

                snapshotName = name;
                machine.snapshotDir = std::string("snapshots\\") + name;
                machine.snapshotResult = 0;
                machine.snapshotCommand = 1;
                snapshotWaiting = 1;
            }
            else if (c >= 100 && c < 100 + (int)list.size())
            {
                std::wstring question = L"Restore snapshot " + list[c - 100].filename().wstring() +
                    L"? The current state of the machine and changes on its hard disk will be lost.";

                if (MessageBoxW((HWND)owner, question.c_str(), L"Snapshots", MB_YESNO | MB_ICONQUESTION) == IDYES)
                {
                    snapshotName = Utf8(list[c - 100].filename().wstring());
                    machine.snapshotDir = Utf8(list[c - 100].wstring());
                    machine.snapshotResult = 0;
                    machine.snapshotCommand = 2;
                    snapshotWaiting = 2;
                }
            }
            else if (c == 2)
            {
                ShellExecuteW((HWND)owner, L"open", L"snapshots", nullptr, nullptr, SW_SHOWNORMAL);
            }

            break;
        }

        case PcControlBar::Full:
            toggleFull = true;
            break;

        case PcControlBar::Crt:
            toggleCrt();
            break;

        default:
            break;
        }

        return true;
    };

    // клавиши, которые забрало окно (Ctrl+Alt+буква): их отпускание гостю не нужно
    bool swallowed[SDL_NUM_SCANCODES] = {};

    uint32_t lastTitle = 0;
    int screenshot = 0;

    while (!powerOff && !machine.powerOffRequested && screen.ProcessEvents())
    {
        // окно потянули: попросить гостя (гостевые дополнения) сменить разрешение; ширина кратна 8, высота — 2
        {
            int rw = 0;
            int rh = 0;

            if (screen.TakeResize(rw, rh))
            {
                machine.desiredWidth = rw & ~7;
                machine.desiredHeight = rh & ~1;
            }
        }

        if (resumePending && machine.snapshotCommand.load() == 0)
        {
            resumePending = false;
            std::error_code ec;
            std::filesystem::remove_all(L"snapshots/suspend", ec);

            if (machine.snapshotResult != 1)
            {
                machine.RequestReset();         // не вышло — обычная загрузка с нуля
            }
        }

        SDLWindow::RawKey key;

        while (screen.PopRawKey(key))
        {
            if (key.scancode < 0 || key.scancode >= SDL_NUM_SCANCODES)
            {
                continue;
            }

            if (!key.down && swallowed[key.scancode])
            {
                swallowed[key.scancode] = false;
                continue;
            }

            // Ctrl+Alt — отпустить мышь
            bool modifier = key.scancode == SDL_SCANCODE_LCTRL || key.scancode == SDL_SCANCODE_RCTRL ||
                key.scancode == SDL_SCANCODE_LALT || key.scancode == SDL_SCANCODE_RALT;

            if (key.down && modifier && key.ctrl && key.alt)
            {
                screen.CaptureMouse(false);
            }

            // горячие клавиши окна: Ctrl+Alt+F, R, P, S, C
            if (key.down && key.ctrl && key.alt)
            {
                bool hotkey = true;

                switch (key.scancode)
                {
                case SDL_SCANCODE_F:
                    screen.ToggleFullscreen();
                    break;

                case SDL_SCANCODE_R:
                    machine.RequestReset();
                    break;

                case SDL_SCANCODE_P:
                    machine.paused = !machine.paused;
                    break;

                case SDL_SCANCODE_S:
                {
                    int w = 0;
                    int h = 0;

                    RenderPcScreen(machine, pixels.data(), w, h, true);

                    SDL_Surface* shot = SDL_CreateRGBSurfaceWithFormatFrom(
                        pixels.data(), w, h, 32, w * 4, SDL_PIXELFORMAT_ARGB8888);

                    if (shot)
                    {
                        std::string name = "screenshot" + std::to_string(++screenshot) + ".bmp";

                        SDL_SaveBMP(shot, name.c_str());
                        SDL_FreeSurface(shot);
                    }

                    break;
                }

                case SDL_SCANCODE_C:
                    toggleCrt();
                    break;

                default:
                    hotkey = false;
                    break;
                }

                if (hotkey)
                {
                    swallowed[key.scancode] = true;
                    continue;
                }
            }

            uint8_t codes[8];

            int n = TranslateKey(key, codes);

            if (n > 0)
            {
                machine.PressKeys(codes, n);
            }
        }

        SDLWindow::MouseState mouse;

        screen.TakeMouse(mouse);

        if (mouse.changed)
        {
            // у PS/2 ось Y направлена вверх, колесо «от себя» — отрицательное
            machine.MoveMouse(mouse.dx, -mouse.dy, -mouse.wheel, mouse.buttons);
        }

        int width = 0;
        int height = 0;

        RenderPcScreen(machine, pixels.data(), width, height, (SDL_GetTicks() / 400) % 2 == 0);

        // снимок экрана и полный экран из строки управления (вне обработки событий)
        if (takeScreenshot)
        {
            takeScreenshot = false;

            SDL_Surface* shot = SDL_CreateRGBSurfaceWithFormatFrom(pixels.data(), width, height, 32, width * 4, SDL_PIXELFORMAT_ARGB8888);

            if (shot)
            {
                std::string name = "screenshot" + std::to_string(++screenshot) + ".bmp";

                SDL_SaveBMP(shot, name.c_str());
                SDL_FreeSurface(shot);
            }
        }

        if (toggleFull)
        {
            toggleFull = false;
            screen.ToggleFullscreen();
        }

        // снимок готов (или не получился)
        if (snapshotWaiting && machine.snapshotResult.load() != 0)
        {
            bool ok = machine.snapshotResult.load() > 0;
            std::wstring text = ok
                ? (snapshotWaiting == 1 ? L"Snapshot saved: " : L"Snapshot restored: ") + Wide(snapshotName)
                : L"Snapshot failed: " + Wide(machine.snapshotError);

            snapshotWaiting = 0;
            machine.snapshotResult = 0;

            MessageBoxW((HWND)screen.NativeHandle(), text.c_str(), L"Snapshots", MB_OK | (ok ? MB_ICONINFORMATION : MB_ICONWARNING));
        }

        // панель управления: указатель у нижнего края окна (мышь не захвачена); выезжает плавно
        {
            int wx = -1;
            int wy = -1;
            int ow = 0;
            int oh = 0;

            screen.OutputSize(ow, oh);

            bool pointer = screen.WindowPointer(wx, wy);

            // в окне панель закреплена внизу (как строка состояния VMware) и не закрывает картинку гостя;
            // на весь экран — выезжает, когда указатель у нижнего края
            bool docked = !screen.IsFullscreen();
            screen.SetDock(docked ? PcControlBar::Height : 0);

            bool want = docked || (pointer && wy >= oh - (bar.Shown() > 0 ? PcControlBar::Height + 16 : 56));

            if (bar.Animate(want))
            {
                uint32_t ticks = SDL_GetTicks();
                uint32_t hddIo = machine.hdd[0].reads + machine.hdd[0].writes;

                if (hddIo != lastHddIo)
                {
                    lastHddIo = hddIo;
                    hddBusyUntil = ticks + 250;
                }

                if (machine.cdrom.reads != lastCdIo)
                {
                    lastCdIo = machine.cdrom.reads;
                    cdBusyUntil = ticks + 250;
                }

                auto name = [](const std::string& path, size_t max) { return Wide(path.empty() ? std::string("-") : ShortName(path, max)); };

                std::vector<PcControlBar::Item> items;

                items.push_back({ PcControlBar::Hdd, name(config.hdd, 16), std::wstring(Lang::TrW(L"Hard disk C:")) + L"  " + Wide(config.hdd),
                    !config.hdd.empty(), ticks < hddBusyUntil, false });
                items.push_back({ PcControlBar::Cd, name(currentCd, 16), Lang::TrW(L"CD/DVD: insert an image or a folder"),
                    !currentCd.empty(), ticks < cdBusyUntil, false });
                items.push_back({ PcControlBar::Floppy, name(currentFloppy, 12), Lang::TrW(L"Floppy A:"), !currentFloppy.empty(), false, false });
                items.push_back({ PcControlBar::Shared, machine.sharedReady ? name(config.sharedFolder, 14) : std::wstring(),
                    machine.sharedReady ? std::wstring(Lang::TrW(L"Shared folder (disk D:), changes go to the computer every 3 s"))
                    : std::wstring(Lang::TrW(L"Shared folder: not connected")), machine.sharedReady, false, false });

                if (config.network)
                {
                    items.push_back({ PcControlBar::Net, L"", machine.net.cable ? Lang::TrW(L"Network: connected (click to unplug the cable)")
                        : Lang::TrW(L"Network: cable unplugged (click to connect)"), machine.net.cable.load(), false, false });
                }

                if (config.audio)
                {
                    items.push_back({ PcControlBar::Sound, L"", speaker.muted ? Lang::TrW(L"Sound off") : Lang::TrW(L"Sound on"),
                        !speaker.muted.load(), false, false });
                }

                items.push_back({ PcControlBar::Pause, L"", machine.paused ? Lang::TrW(L"Resume") : Lang::TrW(L"Pause"),
                    !machine.paused.load(), false, true });
                items.push_back({ PcControlBar::Reset, L"", Lang::TrW(L"Reset the machine"), true, false, false });
                items.push_back({ PcControlBar::CtrlAltDel, L"", Lang::TrW(L"Send Ctrl+Alt+Del"), true, false, false });
                items.push_back({ PcControlBar::Power, L"", Lang::TrW(L"Power button (ACPI shutdown)"), true, false, false });
                items.push_back({ PcControlBar::Snapshot, L"", snapshotWaiting ? Lang::TrW(L"Snapshot in progress...") : Lang::TrW(L"Snapshots"),
                    true, false, true });
                items.push_back({ PcControlBar::Shot, L"", Lang::TrW(L"Screenshot (screenshotN.bmp in the machine folder)"), true, false, false });
                items.push_back({ PcControlBar::Full, L"", Lang::TrW(L"Full screen (Ctrl+Alt+F)"), true, false, false });
                items.push_back({ PcControlBar::Crt, L"", Lang::TrW(L"CRT scanlines (Ctrl+Alt+C)"), crtLines, false, false });

                wchar_t statusText[192];

                // подсказка по мыши — здесь, а не в заголовке окна
                const wchar_t* mouseHint = screen.MouseCaptured() ? Lang::TrW(L"Ctrl+Alt: release mouse") : Lang::TrW(L"Click to capture mouse");

                if (machine.paused)
                {
                    std::swprintf(statusText, 192, L"%ls", Lang::TrW(L"Paused"));
                }
                else if (machine.hvOn)
                {
                    std::swprintf(statusText, 192, L"%ls   \u00B7   %d \u00D7 %d   \u00B7   VT-x", mouseHint, width, height);
                }
                else
                {
                    std::swprintf(statusText, 192, L"%ls   \u00B7   %d \u00D7 %d   \u00B7   %.0f MIPS", mouseHint, width, height, machine.mips.load());
                }

                bar.Render(ow, oh, items, statusText, pointer ? wx : -1, pointer ? wy : -1);
                screen.SetOverlayHd(bar.Pixels(), bar.Width(), PcControlBar::Height, bar.Shown(), bar.Alpha());
            }
            else
            {
                screen.SetOverlay(nullptr, 0, 0);
            }
        }

        screen.PresentPixels(pixels.data(), width, height);

        // заголовок: состояние, скорость, подсказки
        uint32_t now = SDL_GetTicks();

        // энергосбережение: ноутбук на батарее, 20 % и меньше — один раз предложить ограничить скорость эмулятора
        {
            static uint32_t batteryCheckedAt = 0;
            static bool batteryAsked = false;
            SYSTEM_POWER_STATUS power{};

            if (!batteryAsked && now - batteryCheckedAt > 30000 && GetSystemPowerStatus(&power) &&
                power.ACLineStatus == 0 && power.BatteryLifePercent <= 20)
            {
                batteryAsked = true;

                if (screen.MouseCaptured())
                {
                    screen.CaptureMouse(false);
                }

                const SDL_MessageBoxButtonData buttons[] = {
                    { SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT, 0, Lang::Tr("No") },
                    { SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT, 1, Lang::Tr("Limit speed (50%)") },
                };
                std::string text = std::string(Lang::Tr("Low battery")) + " (" + std::to_string(power.BatteryLifePercent) + "%). " +
                    Lang::Tr("Limit the emulator speed to save battery?");
                SDL_MessageBoxData box{ SDL_MESSAGEBOX_WARNING, nullptr, "Dimobox", text.c_str(), 2, buttons, nullptr };
                int choice = 0;

                if (SDL_ShowMessageBox(&box, &choice) == 0 && choice == 1)
                {
                    machine.speedLimit = 50;
                }
            }

            if (now - batteryCheckedAt > 30000)
            {
                batteryCheckedAt = now;
            }
        }

        if (now - lastTitle > 500)
        {
            lastTitle = now;

            char speed[64];

            double mips = machine.mips.load();

            if (machine.hvOn)
            {
                std::snprintf(speed, sizeof(speed), "VT-x (hardware virtualization)");
            }
            else if (mips < 0.5)
            {
                std::snprintf(speed, sizeof(speed), "idle (waiting for input)");
            }
            else
            {
                std::snprintf(speed, sizeof(speed), "%.0f MIPS", mips);
            }

            std::string state = machine.paused ? "PAUSED" : speed;

            std::string hint = screen.MouseCaptured()
                ? "Ctrl+Alt: release mouse"
                : "click: capture mouse";

            // короткий заголовок, как у VMware: имя машины; горячие клавиши и мышь — в строке состояния панели
            (void)hint;
            std::string backend;
            if (machine.config.fastMode)
            {
                backend = machine.hvOn ? " | WHPX" : machine.config.jit ? " | JIT" : " | Interpreter";
            }
            screen.SetTitle(title + backend + (machine.net.nat.Error().empty() ? "" : " | " + machine.net.nat.Error()) + " - Dimobox Virtual PC" + (machine.paused ? std::string(" (") + state + ")" : std::string()));
        }

        // экстремальная скорость: кадр 30 Гц — больше времени процессору гостя
        SDL_Delay(16);
    }

    control.Stop();

    screen.CaptureMouse(false);

    bool suspended = false;

    // окно закрыто пользователем (не выключение гостем и не команда менеджера): предложить приостановку
    if (!powerOff && !machine.powerOffRequested && !resumePending &&
        MessageBoxW((HWND)screen.NativeHandle(), Lang::TrW(L"Save the machine state for a fast start next time?"), L"Dimobox Virtual PC",
            MB_YESNO | MB_ICONQUESTION) == IDYES)
    {
        std::error_code ec;
        std::filesystem::remove_all(L"snapshots/suspend", ec);
        std::filesystem::create_directories(L"snapshots/suspend", ec);
        machine.snapshotDir = "snapshots/suspend";
        machine.snapshotResult = 0;
        machine.snapshotCommand = 3;

        while (machine.snapshotCommand.load() != 0)
        {
            SDL_Delay(20);
        }

        if (machine.snapshotResult == 1)
        {
            suspended = true;
        }
        else
        {
            std::filesystem::remove_all(L"snapshots/suspend", ec);
        }
    }

    running = false;

    worker.join();

    // отпечаток — когда диск уже закрыт: время его изменения больше не сдвинется
    if (suspended)
    {
        machine.hdd[0].Close();
        for (auto& disk : machine.scsiDisks) disk.Close();
        std::ofstream("snapshots/suspend/print.txt", std::ios::binary) << suspendPrint();
    }

    sound.Stop();

    screen.SetRawKeyboard(false);

    timeEndPeriod(1);

    return 0;
}


bool PcMapScancode(SDL_Scancode s, uint8_t& code, bool& extended)
{
    return MapScancode(s, code, extended);
}
