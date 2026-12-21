#include "../DimoboxCore/PcTap.h"
// DimoboxManager: менеджер виртуальных машин для Windows (в духе VirtualBox / VMware).
//
//   Список ВМ (папки в VMs рядом с программой): имя, тип, состояние, память, диски.
//   Создание, настройки, клонирование, удаление ВМ.
//   Управление запущенной ВМ: пауза, сброс, выключение, смена дискеты и CD на ходу
//   (через именованные события Local\DimoboxCore.<pid>.*, см. PcHostControl).
//   Инструменты: создание образа диска (IMG, VHD), демо-дискета, самопроверка эмулятора.
//
// Типы машин: DimoboxOS (собственный процессор и ОС) и PC (x86, BIOS, DOS/Windows).
// Эмулятор запускается как DimoboxCore.exe --vm <папка>.

#define NOMINMAX
#include <windows.h>
#include <commctrl.h>
#include <commdlg.h>
#include <shellapi.h>
#include <shlobj.h>
#include <gdiplus.h>
#include <uxtheme.h>
#include <winhttp.h>
#include <bcrypt.h>
#include <cwctype>
#include <cstdint>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <atomic>
#include <string>
#include <vector>

#include "..\DimoboxCore\VmConfig.h"
#include "..\DimoboxCore\DiskImage.h"
#include "..\DimoboxCore\Lang.h"


// интерфейс на выбранном языке: тексты Win32 проходят через таблицу перевода (нет перевода — английский)
static int DrawTextT(HDC dc, LPCWSTR text, int n, LPRECT r, UINT format)
{
    return ::DrawTextW(dc, n == -1 ? Lang::TrW(text) : text, n, r, format);
}

static BOOL AppendMenuT(HMENU menu, UINT flags, UINT_PTR id, LPCWSTR text)
{
    return ::AppendMenuW(menu, flags, id, (flags & (MF_SEPARATOR | MF_BITMAP | MF_OWNERDRAW)) ? text : Lang::TrW(text));
}

static int MessageBoxT(HWND owner, LPCWSTR text, LPCWSTR caption, UINT type)
{
    return ::MessageBoxW(owner, Lang::TrW(text), Lang::TrW(caption), type);
}

#define DrawTextW DrawTextT
#define AppendMenuW AppendMenuT
#define MessageBoxW MessageBoxT

#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "gdiplus.lib")
#pragma comment(lib, "uxtheme.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "comdlg32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")

// стиль общих элементов (ListView, кнопки) без старой темы Windows
#pragma comment(linker, "/manifestdependency:\"type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

#ifndef WM_DWMCOMPOSITIONCHANGED
#define WM_DWMCOMPOSITIONCHANGED 0x031E
#endif

namespace fs = std::filesystem;


namespace
{

    const wchar_t* MainClass = L"DimoboxManagerMain";
    const wchar_t* FormClass = L"DimoboxManagerForm";
    const wchar_t* DiskFormClass = L"DimoboxManagerDiskForm";
    const wchar_t* EmulatorName = L"DimoboxCore.exe";
    const wchar_t* VmConfigName = L"vm.cfg";

    // команды (кнопки и меню)
    enum
    {
        IdLanguageBase = 900,
        IdNew = 201, IdSettings, IdStart, IdPause, IdReset, IdPowerOff, IdClone, IdDelete, IdRefresh, IdShutdown = 290,
        IdOpenFolder, IdCreateDisk, IdDemoFloppy, IdDemoIso, IdSelfTest, IdShortcuts, IdAbout, IdExit, IdGuide, IdStore, IdCoreApps,
        IdFormOk = 301, IdFormCancel, IdMachine, IdBrowseFloppy, IdBrowseHdd, IdBrowseCd,
        IdEjectFloppy, IdEjectCd, IdDiskBrowse, IdTabs, IdBrowseBios, IdClearBios, IdForgetKeys, IdHostClock, IdBrowseLogo,
        IdGuestIso = 390, IdLegacyStorage,
        IdVmList = 400, IdPreset, IdFirmware, IdBrowseUefi, IdBrowseShared, IdClearShared, IdEnableHv
    };

    const wchar_t* DetailsClass = L"DimoboxManagerDetails";

    // панель инструментов с иконками, список ВМ слева, карточки справа
    const int ToolWidth = 74;
    const int ToolHeight = 60;
    int ToolbarBand = 76;
    const int ListWidth = 330;
    const UINT_PTR StateTimer = 1;

    HWND gMain = nullptr;
    HWND gList = nullptr;
    HWND gDetails = nullptr;
    HFONT gFont = nullptr;

    // масштаб экрана и перевод координат формы настроек: слева полоса разделов, размеры — от DPI
    float gScale = 1.0f;
    bool gFormOn = false;

    int FX(int x) { return gFormOn ? (int)((x + 150) * gScale) : x; }
    int FY(int y) { return gFormOn ? (int)((y - 30) * gScale) : y; }
    int FS(int v) { return gFormOn ? (int)(v * gScale) : v; }
    int FW(int w) { return gFormOn ? (int)((w >= 500 ? w + 100 : w) * gScale) : w; }
    HFONT gMono = nullptr;
    HFONT gBold = nullptr;
    HFONT gTitle = nullptr;

    struct ToolButtonInfo
    {
        const wchar_t* text;
        int id;
    };

    const ToolButtonInfo ToolButtons[] =
    {
        { L"New", IdNew }, { L"Settings", IdSettings },
        { L"Start", IdStart }, { L"Pause", IdPause }, { L"Reset", IdReset }, { L"Power off", IdPowerOff },
        { L"Clone", IdClone }, { L"Delete", IdDelete }, { L"New disk", IdCreateDisk }, { L"Refresh", IdRefresh },
    };

    struct VmItem
    {
        std::string folder;
        VmConfig config;
    };

    std::vector<VmItem> gVms;

    // запущенные ВМ: процесс эмулятора
    struct Running
    {
        std::wstring folder;
        HANDLE process = nullptr;
        DWORD pid = 0;
        bool paused = false;
    };

    std::vector<Running> gRunning;

    std::wstring SizeText(unsigned int mb);

    fs::path gExeDir;


    std::wstring ToWide(const std::string& text)
    {
        int n = MultiByteToWideChar(CP_UTF8, 0, text.data(), (int)text.size(), nullptr, 0);

        std::wstring out((size_t)n, L'\0');

        if (n > 0)
        {
            MultiByteToWideChar(CP_UTF8, 0, text.data(), (int)text.size(), out.data(), n);
        }

        return out;
    }


    std::string ToUtf8(const std::wstring& text)
    {
        int n = WideCharToMultiByte(CP_UTF8, 0, text.data(), (int)text.size(), nullptr, 0, nullptr, nullptr);

        std::string out((size_t)n, '\0');

        if (n > 0)
        {
            WideCharToMultiByte(CP_UTF8, 0, text.data(), (int)text.size(), out.data(), n, nullptr, nullptr);
        }

        return out;
    }


    void ShowError(HWND owner, const std::string& text)
    {
        MessageBoxW(owner, ToWide(text).c_str(), L"DimoboxManager", MB_OK | MB_ICONERROR);
    }


    void ShowInfo(HWND owner, const std::wstring& text)
    {
        MessageBoxW(owner, text.c_str(), L"DimoboxManager", MB_OK | MB_ICONINFORMATION);
    }


    // ---- аппаратная виртуализация (Windows Hypervisor Platform) ----

    // гипервизор Windows работает и доступен программам
    bool HypervisorReady()
    {
        HMODULE hv = LoadLibraryW(L"WinHvPlatform.dll");

        if (!hv)
        {
            return false;
        }

        using GetCapability = HRESULT(WINAPI*)(int code, void* buffer, UINT32 size, UINT32* written);
        auto get = (GetCapability)GetProcAddress(hv, "WHvGetCapability");

        // код 0 — WHvCapabilityCodeHypervisorPresent, ответ — BOOL в начале буфера
        uint8_t buffer[64] = {};
        UINT32 written = 0;

        return get && SUCCEEDED(get(0, buffer, sizeof(buffer), &written)) && *(BOOL*)buffer;
    }

    // «больше не спрашивать» при запуске машины
    bool HvAskAllowed()
    {
        DWORD value = 1, size = sizeof(value);

        if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Dimobox", L"HvAsk", RRF_RT_REG_DWORD, nullptr, &value, &size) != ERROR_SUCCESS)
        {
            return true;
        }

        return value != 0;
    }

    void SetHvAsk(bool ask)
    {
        DWORD value = ask ? 1 : 0;

        RegSetKeyValueW(HKEY_CURRENT_USER, L"Software\\Dimobox", L"HvAsk", REG_DWORD, &value, sizeof(value));
    }

    // включить компонент Windows (с запросом прав администратора); confirm — сначала предупредить
    void EnableHypervisor(HWND owner, bool confirm)
    {
        if (confirm && MessageBoxW(owner,
            L"Dimobox will turn on the Windows component \"Windows Hypervisor Platform\" so that virtual machines run on the real processor (as fast as VMware).\n\n"
            L"- Windows will ask for administrator rights.\n"
            L"- The computer must be restarted afterwards.\n"
            L"- Windows itself will then run on the Hyper-V hypervisor: very old VMware (before 15.5) and VirtualBox (before 6.0) stop working, some games with anti-cheat may refuse to start.\n"
            L"- It can be turned off the same way: \"Turn Windows features on or off\".\n\n"
            L"Continue?", L"Hardware virtualization", MB_YESNO | MB_ICONWARNING) != IDYES)
        {
            return;
        }

        SHELLEXECUTEINFOW info{};

        info.cbSize = sizeof(info);
        info.fMask = SEE_MASK_NOCLOSEPROCESS;
        info.hwnd = owner;
        info.lpVerb = L"runas";
        info.lpFile = L"powershell.exe";
        info.lpParameters = L"-NoProfile -ExecutionPolicy Bypass -WindowStyle Hidden -Command \""
            L"$r = Enable-WindowsOptionalFeature -Online -FeatureName HypervisorPlatform -All -NoRestart; "
            L"bcdedit /set hypervisorlaunchtype auto | Out-Null; if ($r) { exit 0 } else { exit 1 }\"";
        info.nShow = SW_HIDE;

        // отказ в правах администратора — ничего не меняется
        if (!ShellExecuteExW(&info) || !info.hProcess)
        {
            return;
        }

        HCURSOR old = SetCursor(LoadCursor(nullptr, IDC_WAIT));

        WaitForSingleObject(info.hProcess, INFINITE);

        DWORD code = 1;
        GetExitCodeProcess(info.hProcess, &code);
        CloseHandle(info.hProcess);
        SetCursor(old);

        if (code != 0)
        {
            MessageBoxW(owner, L"Windows could not turn on the component. Turn it on by hand: Start - \"Turn Windows features on or off\" - \"Windows Hypervisor Platform\".",
                L"Hardware virtualization", MB_OK | MB_ICONERROR);
            return;
        }

        if (MessageBoxW(owner, L"The component is on. It starts working after the computer restarts. Restart now?",
            L"Hardware virtualization", MB_YESNO | MB_ICONQUESTION) == IDYES)
        {
            ShellExecuteW(owner, L"open", L"shutdown.exe", L"/r /t 5", nullptr, SW_HIDE);
        }
    }


    // переносная версия: машины в VMs рядом с программой; установленная (Program Files без прав
    // на запись) — в «Документы\Dimobox VMs»
    fs::path VmsDir()
    {
        static fs::path dir = []
        {
            fs::path local = gExeDir / L"VMs";

            std::error_code ec;

            fs::create_directories(local, ec);

            fs::path probe = local / L".dimobox_write_test";
            HANDLE h = CreateFileW(probe.wstring().c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);

            if (h != INVALID_HANDLE_VALUE)
            {
                CloseHandle(h);
                return local;
            }

            PWSTR documents = nullptr;
            fs::path result = local;

            if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &documents)))
            {
                result = fs::path(documents) / L"Dimobox VMs";
                CoTaskMemFree(documents);
            }

            fs::create_directories(result, ec);

            return result;
        }();

        return dir;
    }


    std::wstring FileName(const std::string& path)
    {
        if (path.empty())
        {
            return L"empty";
        }

        return fs::path(ToWide(path)).filename().wstring();
    }


    // ---- запущенные ВМ ----

    Running* FindRunning(const std::string& folder)
    {
        std::wstring w = ToWide(folder);

        for (Running& r : gRunning)
        {
            if (_wcsicmp(r.folder.c_str(), w.c_str()) == 0)
            {
                return &r;
            }
        }

        return nullptr;
    }


    // убирает завершившиеся процессы; true — что-то изменилось
    bool ReapRunning()
    {
        bool changed = false;

        for (size_t i = 0; i < gRunning.size();)
        {
            if (WaitForSingleObject(gRunning[i].process, 0) == WAIT_OBJECT_0)
            {
                CloseHandle(gRunning[i].process);
                gRunning.erase(gRunning.begin() + (long long)i);
                changed = true;
            }
            else
            {
                i++;
            }
        }

        return changed;
    }


    // команда эмулятору: PowerOff, Reset, Pause, Media
    bool SendVmCommand(const Running& vm, const wchar_t* command)
    {
        std::wstring name = L"Local\\DimoboxCore." + std::to_wstring(vm.pid) + L"." + command;

        HANDLE event = OpenEventW(EVENT_MODIFY_STATE, FALSE, name.c_str());

        if (!event)
        {
            return false;
        }

        BOOL ok = SetEvent(event);

        CloseHandle(event);

        return ok != FALSE;
    }


    // ---- список ----

    void UiSortVms();

    void ScanVms()
    {
        gVms.clear();

        std::error_code ec;

        fs::create_directories(VmsDir(), ec);

        for (const fs::directory_entry& entry : fs::directory_iterator(VmsDir(), ec))
        {
            if (!entry.is_directory(ec))
            {
                continue;
            }

            fs::path cfg = entry.path() / VmConfigName;

            VmItem item;

            item.folder = ToUtf8(entry.path().wstring());

            if (fs::exists(cfg, ec) && VmConfig::Load(ToUtf8(cfg.wstring()), item.config))
            {
                gVms.push_back(item);
            }
        }

        UiSortVms();
    }


    std::wstring StateText(const VmItem& vm)
    {
        Running* r = FindRunning(vm.folder);

        if (!r)
        {
            return L"Powered off";
        }

        return r->paused ? L"Paused" : L"Running";
    }


    std::wstring DisksText(const VmConfig& c)
    {
        if (!c.IsPc())
        {
            return L"DimoboxOS.dmb";
        }

        std::wstring text;

        if (!c.hdd.empty())
        {
            text += L"C: " + FileName(c.hdd);
        }

        if (!c.cdrom.empty())
        {
            text += (text.empty() ? L"" : L", ") + std::wstring(L"CD: ") + FileName(c.cdrom);
        }

        if (!c.floppy.empty())
        {
            text += (text.empty() ? L"" : L", ") + std::wstring(L"A: ") + FileName(c.floppy);
        }

        return text.empty() ? L"no disks" : text;
    }


    int SelectedVm()
    {
        int index = (int)SendMessageW(gList, LB_GETCURSEL, 0, 0);

        if (index < 0 || index >= (int)gVms.size())
        {
            return -1;
        }

        return index;
    }


    // ---- рисование (GDI): иконки панели, список ВМ, карточки ----

    void FillRectColor(HDC dc, int x, int y, int w, int h, COLORREF color)
    {
        RECT r{ x, y, x + w, y + h };
        HBRUSH b = CreateSolidBrush(color);

        FillRect(dc, &r, b);
        DeleteObject(b);
    }


    // вертикальный градиент
    void Gradient(HDC dc, const RECT& r, COLORREF top, COLORREF bottom)
    {
        int h = r.bottom - r.top;

        for (int i = 0; i < h; i++)
        {
            int t = h > 1 ? i * 255 / (h - 1) : 0;

            COLORREF c = RGB(
                (GetRValue(top) * (255 - t) + GetRValue(bottom) * t) / 255,
                (GetGValue(top) * (255 - t) + GetGValue(bottom) * t) / 255,
                (GetBValue(top) * (255 - t) + GetBValue(bottom) * t) / 255);

            FillRectColor(dc, r.left, r.top + i, r.right - r.left, 1, c);
        }
    }


    void Shape(HDC dc, COLORREF fill, COLORREF line, int width)
    {
        SelectObject(dc, CreateSolidBrush(fill));
        DeleteObject(SelectObject(dc, CreatePen(PS_SOLID, width, line)));
    }


    void EndShape(HDC dc)
    {
        DeleteObject(SelectObject(dc, GetStockObject(NULL_BRUSH)));
        DeleteObject(SelectObject(dc, GetStockObject(BLACK_PEN)));
    }


    void Polygon(HDC dc, std::initializer_list<POINT> points, COLORREF fill, COLORREF line)
    {
        std::vector<POINT> p(points);

        Shape(dc, fill, line, 1);
        ::Polygon(dc, p.data(), (int)p.size());
        EndShape(dc);
    }


    void Disc(HDC dc, int cx, int cy, int r, COLORREF fill, COLORREF line)
    {
        Shape(dc, fill, line, 1);
        Ellipse(dc, cx - r, cy - r, cx + r + 1, cy + r + 1);
        EndShape(dc);
    }


    void ThickLine(HDC dc, int x0, int y0, int x1, int y1, int width, COLORREF color)
    {
        HPEN pen = CreatePen(PS_SOLID, width, color);
        HGDIOBJ old = SelectObject(dc, pen);

        MoveToEx(dc, x0, y0, nullptr);
        LineTo(dc, x1, y1);

        SelectObject(dc, old);
        DeleteObject(pen);
    }


    // монитор: экран цвета screen, на нём буква mark
    void Monitor(HDC dc, int x, int y, int size, COLORREF screen, const wchar_t* mark)
    {
        int w = size, h = size * 3 / 4;

        Shape(dc, RGB(70, 76, 86), RGB(40, 44, 50), 1);
        RoundRect(dc, x, y, x + w, y + h, 6, 6);
        EndShape(dc);

        RECT s{ x + 3, y + 3, x + w - 3, y + h - 4 };

        Gradient(dc, s, screen, RGB(GetRValue(screen) / 2, GetGValue(screen) / 2, GetBValue(screen) / 2));

        Polygon(dc, { { x + w / 2 - 4, y + h }, { x + w / 2 + 4, y + h }, { x + w / 2 + 7, y + h + 5 }, { x + w / 2 - 7, y + h + 5 } },
            RGB(90, 96, 106), RGB(60, 64, 70));

        if (mark)
        {
            SetBkMode(dc, TRANSPARENT);
            SetTextColor(dc, RGB(255, 255, 255));
            HGDIOBJ old = SelectObject(dc, gBold);
            DrawTextW(dc, mark, -1, &s, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            SelectObject(dc, old);
        }
    }


    // значок состояния: зелёный треугольник, пауза, серый кружок
    void StateBadge(HDC dc, int cx, int cy, int state)
    {
        COLORREF fill = state == 2 ? RGB(46, 160, 67) : (state == 1 ? RGB(230, 150, 20) : RGB(150, 150, 150));

        Disc(dc, cx, cy, 8, fill, RGB(255, 255, 255));

        if (state == 2)
        {
            Polygon(dc, { { cx - 2, cy - 4 }, { cx + 4, cy }, { cx - 2, cy + 4 } }, RGB(255, 255, 255), RGB(255, 255, 255));
        }
        else if (state == 1)
        {
            FillRectColor(dc, cx - 3, cy - 4, 2, 8, RGB(255, 255, 255));
            FillRectColor(dc, cx + 1, cy - 4, 2, 8, RGB(255, 255, 255));
        }
    }


    // иконка кнопки панели инструментов 32x32
    void ToolIcon(HDC dc, int id, int x, int y, bool enabled)
    {
        auto c = [&](COLORREF color)
        {
            if (enabled)
            {
                return color;
            }

            int g = (GetRValue(color) + GetGValue(color) + GetBValue(color)) / 3;

            g = 150 + g / 4;

            return RGB(g, g, g);
        };

        int cx = x + 16, cy = y + 16;

        switch (id)
        {
        case IdNew:
            Monitor(dc, x + 2, y + 4, 26, c(RGB(40, 120, 220)), nullptr);
            Disc(dc, x + 25, y + 7, 7, c(RGB(255, 200, 30)), c(RGB(200, 140, 0)));
            ThickLine(dc, x + 25, y + 3, x + 25, y + 11, 2, RGB(255, 255, 255));
            ThickLine(dc, x + 21, y + 7, x + 29, y + 7, 2, RGB(255, 255, 255));
            break;

        case IdSettings:
        {
            // шестерёнка: 16 вершин через одну на двух радиусах
            std::vector<POINT> p;

            for (int i = 0; i < 32; i++)
            {
                double a = i * 3.14159265 / 16;
                int r = (i / 2) % 2 ? 10 : 14;

                p.push_back({ cx + (int)(r * std::cos(a)), cy + (int)(r * std::sin(a)) });
            }

            Shape(dc, c(RGB(240, 160, 40)), c(RGB(170, 100, 10)), 1);
            ::Polygon(dc, p.data(), (int)p.size());
            EndShape(dc);
            Disc(dc, cx, cy, 5, RGB(250, 250, 250), c(RGB(170, 100, 10)));
            break;
        }

        case IdStart:
            Polygon(dc, { { x + 7, y + 3 }, { x + 29, y + 16 }, { x + 7, y + 29 } }, c(RGB(46, 170, 70)), c(RGB(20, 110, 40)));
            Polygon(dc, { { x + 10, y + 8 }, { x + 22, y + 15 }, { x + 10, y + 15 } }, c(RGB(120, 220, 140)), c(RGB(120, 220, 140)));
            break;

        case IdPause:
            Shape(dc, c(RGB(60, 120, 210)), c(RGB(30, 70, 150)), 1);
            RoundRect(dc, x + 7, y + 5, x + 14, y + 28, 3, 3);
            RoundRect(dc, x + 18, y + 5, x + 25, y + 28, 3, 3);
            EndShape(dc);
            break;

        case IdReset:
        case IdRefresh:
        {
            COLORREF col = id == IdReset ? c(RGB(230, 140, 20)) : c(RGB(46, 150, 70));
            HPEN pen = CreatePen(PS_SOLID, 4, col);
            HGDIOBJ old = SelectObject(dc, pen);

            Arc(dc, x + 5, y + 5, x + 27, y + 27, x + 27, y + 12, x + 16, y + 5);

            SelectObject(dc, old);
            DeleteObject(pen);

            Polygon(dc, { { x + 22, y + 2 }, { x + 30, y + 12 }, { x + 19, y + 13 } }, col, col);
            break;
        }

        case IdPowerOff:
        {
            HPEN pen = CreatePen(PS_SOLID, 4, c(RGB(210, 40, 40)));
            HGDIOBJ old = SelectObject(dc, pen);

            Arc(dc, x + 5, y + 6, x + 27, y + 28, x + 11, y + 6, x + 21, y + 6);

            SelectObject(dc, old);
            DeleteObject(pen);

            ThickLine(dc, cx, y + 3, cx, y + 16, 4, c(RGB(210, 40, 40)));
            break;
        }

        case IdClone:
            Shape(dc, c(RGB(200, 220, 245)), c(RGB(70, 100, 150)), 1);
            Rectangle(dc, x + 4, y + 3, x + 20, y + 23);
            Rectangle(dc, x + 12, y + 9, x + 28, y + 29);
            EndShape(dc);
            ThickLine(dc, x + 16, y + 15, x + 24, y + 15, 2, c(RGB(70, 100, 150)));
            ThickLine(dc, x + 16, y + 20, x + 24, y + 20, 2, c(RGB(70, 100, 150)));
            break;

        case IdDelete:
            ThickLine(dc, x + 7, y + 7, x + 25, y + 25, 6, c(RGB(200, 40, 40)));
            ThickLine(dc, x + 25, y + 7, x + 7, y + 25, 6, c(RGB(200, 40, 40)));
            break;

        case IdCreateDisk:
            Shape(dc, c(RGB(180, 185, 195)), c(RGB(90, 95, 105)), 1);
            RoundRect(dc, x + 3, y + 8, x + 29, y + 26, 5, 5);
            EndShape(dc);
            Disc(dc, x + 23, y + 17, 3, c(RGB(60, 200, 90)), c(RGB(30, 120, 50)));
            FillRectColor(dc, x + 7, y + 15, 10, 3, c(RGB(110, 115, 125)));
            break;

        default:
            break;
        }
    }


    void DrawToolButton(const DRAWITEMSTRUCT* d)
    {
        HDC dc = d->hDC;
        RECT r = d->rcItem;

        bool pressed = (d->itemState & ODS_SELECTED) != 0;
        bool disabled = (d->itemState & ODS_DISABLED) != 0;

        RECT bg = r;

        Gradient(dc, bg, RGB(250, 251, 253), RGB(232, 236, 242));

        if (pressed)
        {
            Gradient(dc, bg, RGB(200, 222, 248), RGB(220, 235, 252));
        }

        HPEN pen = CreatePen(PS_SOLID, 1, pressed ? RGB(100, 150, 210) : RGB(205, 210, 218));
        HGDIOBJ oldPen = SelectObject(dc, pen);
        HGDIOBJ oldBrush = SelectObject(dc, GetStockObject(NULL_BRUSH));

        RoundRect(dc, r.left, r.top, r.right, r.bottom, 6, 6);

        SelectObject(dc, oldBrush);
        SelectObject(dc, oldPen);
        DeleteObject(pen);

        int shift = pressed ? 1 : 0;

        ToolIcon(dc, (int)d->CtlID, r.left + (r.right - r.left - 32) / 2 + shift, r.top + 5 + shift, !disabled);

        wchar_t text[64] = {};

        GetWindowTextW(d->hwndItem, text, 64);

        RECT t{ r.left, r.top + 40 + shift, r.right, r.bottom };

        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, disabled ? RGB(160, 160, 160) : RGB(30, 30, 30));
        HGDIOBJ oldFont = SelectObject(dc, gFont);
        DrawTextW(dc, text, -1, &t, DT_CENTER | DT_TOP | DT_SINGLELINE);
        SelectObject(dc, oldFont);
    }


    int VmState(const VmItem& vm)
    {
        Running* r = FindRunning(vm.folder);

        return !r ? 0 : (r->paused ? 1 : 2);
    }


    void DrawVmItem(const DRAWITEMSTRUCT* d)
    {
        if (d->itemID == (UINT)-1 || d->itemID >= gVms.size())
        {
            return;
        }

        HDC dc = d->hDC;
        RECT r = d->rcItem;

        const VmItem& vm = gVms[d->itemID];

        bool selected = (d->itemState & ODS_SELECTED) != 0;

        FillRectColor(dc, r.left, r.top, r.right - r.left, r.bottom - r.top, RGB(255, 255, 255));

        if (selected)
        {
            RECT s{ r.left + 2, r.top + 2, r.right - 2, r.bottom - 2 };

            Gradient(dc, s, RGB(220, 236, 252), RGB(196, 222, 248));

            HPEN pen = CreatePen(PS_SOLID, 1, RGB(125, 170, 225));
            HGDIOBJ op = SelectObject(dc, pen);
            HGDIOBJ ob = SelectObject(dc, GetStockObject(NULL_BRUSH));

            RoundRect(dc, s.left, s.top, s.right, s.bottom, 6, 6);

            SelectObject(dc, ob);
            SelectObject(dc, op);
            DeleteObject(pen);
        }

        bool pc = vm.config.IsPc();

        Monitor(dc, r.left + 10, r.top + 9, 44, pc ? RGB(30, 110, 210) : RGB(130, 60, 190), pc ? L"x86" : L"D");

        int state = VmState(vm);

        StateBadge(dc, r.left + 50, r.top + 40, state);

        SetBkMode(dc, TRANSPARENT);

        RECT name{ r.left + 66, r.top + 8, r.right - 6, r.top + 28 };

        std::wstring title = ToWide(vm.config.name);

        SetTextColor(dc, RGB(20, 20, 20));
        HGDIOBJ old = SelectObject(dc, gBold);
        DrawTextW(dc, title.c_str(), -1, &name, DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS);

        std::wstring info = std::wstring(pc ? L"PC (x86)" : L"DimoboxOS") + L"  \x2022  " +
            std::to_wstring(vm.config.ramMb) + L" MB  \x2022  ";

        RECT line{ r.left + 66, r.top + 30, r.right - 6, r.top + 50 };

        SelectObject(dc, gFont);
        SetTextColor(dc, RGB(100, 100, 100));
        DrawTextW(dc, info.c_str(), -1, &line, DT_LEFT | DT_SINGLELINE);

        SIZE size{};

        GetTextExtentPoint32W(dc, info.c_str(), (int)info.size(), &size);

        line.left += size.cx;

        SetTextColor(dc, state == 2 ? RGB(30, 140, 50) : (state == 1 ? RGB(200, 120, 0) : RGB(100, 100, 100)));
        DrawTextW(dc, state == 2 ? L"Running" : (state == 1 ? L"Paused" : L"Powered off"), -1, &line, DT_LEFT | DT_SINGLELINE);

        SelectObject(dc, old);
    }


    // размер диска: виртуальный для DDI и VHD
    std::wstring DiskInfo(const std::string& folder, const std::string& image)
    {
        fs::path p = ToWide(image);

        if (p.is_relative())
        {
            p = fs::path(ToWide(folder)) / p;
        }

        std::error_code ec;

        uint64_t bytes = fs::file_size(p, ec);

        if (ec)
        {
            return FileName(image) + L" (not found)";
        }

        std::wstring kind = L"IMG";

        FILE* f = nullptr;

        if (_wfopen_s(&f, p.wstring().c_str(), L"rb") == 0 && f)
        {
            uint8_t head[32] = {};

            if (fread(head, 1, 32, f) == 32 && std::memcmp(head, "DMBXDDI1", 8) == 0)
            {
                std::memcpy(&bytes, head + 16, 8);
                kind = L"DDI";
            }
            else if (_fseeki64(f, -512, SEEK_END) == 0)
            {
                uint8_t foot[512] = {};

                if (fread(foot, 1, 512, f) == 512 && std::memcmp(foot, "conectix", 8) == 0)
                {
                    bytes = 0;

                    for (int i = 0; i < 8; i++)
                    {
                        bytes = (bytes << 8) | foot[48 + i];
                    }

                    kind = L"VHD";
                }
            }

            fclose(f);
        }

        uint64_t mb = bytes / (1024 * 1024);

        std::wstring size = mb >= 10240 ? std::to_wstring(mb / 1024) + L" GB" : std::to_wstring(mb) + L" MB";

        return FileName(image) + L"  (" + kind + L", " + size + L")";
    }


    std::wstring BootName(const std::string& key)
    {
        return key == "hdd" ? L"Hard disk" : (key == "cd" ? L"CD/DVD" : L"Floppy");
    }


    // порядок загрузки как в PcConfig::BootSequence
    std::vector<std::string> BootOrderOf(const VmConfig& c)
    {
        std::vector<std::string> out;

        auto add = [&](const std::string& d)
        {
            if ((d == "floppy" || d == "hdd" || d == "cd") && std::find(out.begin(), out.end(), d) == out.end())
            {
                out.push_back(d);
            }
        };

        size_t start = 0;

        while (!c.bootOrder.empty() && start <= c.bootOrder.size())
        {
            size_t comma = c.bootOrder.find(',', start);

            add(c.bootOrder.substr(start, comma == std::string::npos ? std::string::npos : comma - start));

            if (comma == std::string::npos)
            {
                break;
            }

            start = comma + 1;
        }

        if (out.empty())
        {
            add(c.boot);
            add("hdd");
            add("cd");
        }

        add("floppy");
        add("hdd");
        add("cd");

        return out;
    }


    // карточка: заголовок и строки «ключ — значение»; возвращает высоту
    int Card(HDC dc, int x, int y, int w, COLORREF accent, const wchar_t* title,
        const std::vector<std::pair<std::wstring, std::wstring>>& lines)
    {
        int h = 30 + (int)lines.size() * 20 + 8;

        FillRectColor(dc, x, y, w, h, RGB(255, 255, 255));

        RECT head{ x, y, x + w, y + 26 };

        Gradient(dc, head, RGB(240, 244, 250), RGB(226, 233, 243));

        FillRectColor(dc, x, y, 4, 26, accent);

        HPEN pen = CreatePen(PS_SOLID, 1, RGB(210, 216, 226));
        HGDIOBJ op = SelectObject(dc, pen);
        HGDIOBJ ob = SelectObject(dc, GetStockObject(NULL_BRUSH));

        Rectangle(dc, x, y, x + w, y + h);

        SelectObject(dc, ob);
        SelectObject(dc, op);
        DeleteObject(pen);

        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, RGB(30, 50, 90));

        HGDIOBJ old = SelectObject(dc, gBold);

        RECT t{ x + 12, y + 4, x + w - 8, y + 24 };

        DrawTextW(dc, title, -1, &t, DT_LEFT | DT_SINGLELINE | DT_VCENTER);

        SelectObject(dc, gFont);

        int ly = y + 32;

        for (const auto& l : lines)
        {
            RECT k{ x + 12, ly, x + 150, ly + 20 };
            RECT v{ x + 152, ly, x + w - 8, ly + 20 };

            SetTextColor(dc, RGB(110, 110, 110));
            DrawTextW(dc, l.first.c_str(), -1, &k, DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS);

            SetTextColor(dc, RGB(20, 20, 20));
            DrawTextW(dc, l.second.c_str(), -1, &v, DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS);

            ly += 20;
        }

        SelectObject(dc, old);

        return h;
    }


    void PaintDetails(HWND hwnd, HDC dc)
    {
        RECT client;

        GetClientRect(hwnd, &client);

        int width = client.right;

        FillRectColor(dc, 0, 0, client.right, client.bottom, RGB(246, 248, 251));

        int index = SelectedVm();

        SetBkMode(dc, TRANSPARENT);

        if (index < 0)
        {
            RECT t{ 20, 20, width - 20, 80 };

            SetTextColor(dc, RGB(90, 90, 90));
            HGDIOBJ old = SelectObject(dc, gTitle);
            DrawTextW(dc, gVms.empty() ? L"Welcome to DimoboxManager" : L"Select a virtual machine", -1, &t, DT_LEFT | DT_SINGLELINE);
            SelectObject(dc, gFont);

            RECT s{ 20, 64, width - 20, 140 };

            DrawTextW(dc, L"Press New to create a virtual machine: PC (x86) for DOS and Windows,\n"
                L"or DimoboxOS. Help \x2192 User guide (F1) explains how to install an OS.", -1, &s, DT_LEFT);
            SelectObject(dc, old);
            return;
        }

        const VmItem& vm = gVms[index];
        const VmConfig& c = vm.config;

        bool pc = c.IsPc();
        int state = VmState(vm);

        // заголовок
        Monitor(dc, 18, 14, 56, pc ? RGB(30, 110, 210) : RGB(130, 60, 190), pc ? L"x86" : L"D");
        StateBadge(dc, 70, 50, state);

        RECT name{ 92, 12, width - 200, 44 };

        SetTextColor(dc, RGB(20, 30, 50));
        HGDIOBJ old = SelectObject(dc, gTitle);
        DrawTextW(dc, ToWide(c.name).c_str(), -1, &name, DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS);

        SelectObject(dc, gFont);

        RECT sub{ 94, 46, width - 200, 66 };

        SetTextColor(dc, state == 2 ? RGB(30, 140, 50) : (state == 1 ? RGB(200, 120, 0) : RGB(100, 100, 100)));

        std::wstring status = std::wstring(state == 2 ? L"\x25B6 Running" : (state == 1 ? L"\x2016 Paused" : L"\x25CF Powered off")) +
            L"     " + (pc ? L"IBM PC compatible (x86)" : L"DimoboxOS machine");

        DrawTextW(dc, status.c_str(), -1, &sub, DT_LEFT | DT_SINGLELINE);

        // превью экрана
        int pw = 160, ph = 100, px = width - pw - 20, py = 12;

        if (px > 300)
        {
            FillRectColor(dc, px - 4, py - 4, pw + 8, ph + 8, RGB(60, 64, 72));

            RECT screen{ px, py, px + pw, py + ph };

            if (state == 0)
            {
                FillRectColor(dc, px, py, pw, ph, RGB(10, 10, 12));
            }
            else
            {
                Gradient(dc, screen, RGB(0, 100, 110), RGB(0, 50, 70));
            }

            SetTextColor(dc, state == 0 ? RGB(110, 110, 110) : RGB(220, 255, 230));
            DrawTextW(dc, state == 0 ? L"Powered off" : (state == 1 ? L"Paused" : L"Running"), -1, &screen,
                DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        }

        std::wstring folder = ToWide(vm.folder);

        // карточки в две колонки
        int top = 124;
        int gap = 12;
        int colW = width >= 760 ? (width - 20 * 2 - gap) / 2 : width - 40;
        bool two = width >= 760;
        int x0 = 20, x1 = 20 + colW + gap;
        int y0 = top, y1 = top;

        // карточка — в более короткую колонку
        auto place = [&](COLORREF accent, const wchar_t* title, const std::vector<std::pair<std::wstring, std::wstring>>& lines)
        {
            if (two && y1 < y0)
            {
                y1 += Card(dc, x1, y1, colW, accent, title, lines) + gap;
            }
            else
            {
                y0 += Card(dc, x0, y0, colW, accent, title, lines) + gap;
            }
        };

        place(RGB(40, 120, 220), L"General", {
            { L"Name", ToWide(c.name) },
            { L"Type", pc ? L"PC (x86)" : L"DimoboxOS" },
            { L"Folder", folder } });

        if (pc)
        {
            std::vector<std::string> order = BootOrderOf(c);

            place(RGB(46, 160, 67), L"System", {
                { L"Base memory", SizeText(c.ramMb) + (c.ramMb > 3072 ? L" (above 3 GB needs PAE in the guest)" : L"") },
                { L"Processor", std::wstring(c.x64 ? L"Dimobox x86-64 (long mode, PAE, NX, x87" : L"Dimobox x86 P6 (PAE, NX, SYSENTER, x87") + (c.sse ? L", SSE2)" : L")") },
                { L"Boot order", BootName(order[0]) + L", " + BootName(order[1]) + L", " + BootName(order[2]) },
                { L"Chipset", c.acpi ? (c.hpetEnabled ? L"440FX + PIIX4, ACPI, APIC, HPET" : L"440FX + PIIX4, ACPI, APIC") : (c.hpetEnabled ? L"440FX + PIIX4, HPET, no ACPI" : L"440FX + PIIX4, no ACPI / HPET") } });

            place(RGB(230, 150, 20), L"Storage", {
                { L"Controller", c.sataMode == "ahci" ? L"SATA AHCI (ICH9), CD on IDE" : L"IDE (PIIX4)" },
                { c.sataMode == "ahci" ? L"SATA port 0" : L"IDE primary master", c.hdd.empty() ? L"[empty]" : DiskInfo(vm.folder, c.hdd) },
                { L"IDE secondary master", c.cdrom.empty() ? L"[optical drive] empty" : L"[CD/DVD] " + FileName(c.cdrom) },
                { L"Floppy A:", c.floppy.empty() ? L"[empty]" : FileName(c.floppy) } });

            long long hours = c.timeOffset / 3600;

            place(RGB(130, 60, 190), L"BIOS / Firmware", {
                { L"Firmware", c.firmware == "uefi" ? L"UEFI: " + FileName(c.uefiImage) : (c.firmware == "rom" ? L"BIOS ROM: " + FileName(c.biosRom) : L"Dimobox PC BIOS 1.2 (legacy)") },
                { L"Secure Boot", c.secureBoot ? L"Enabled" : L"Disabled" },
                { L"Boot logo", (c.showLogo ? L"On, " : L"Text POST, ") + std::to_wstring(c.logoMs / 1000) + L" s" },
                { L"VM clock", c.timeOffset == 0 ? L"host time" : (hours >= 0 ? L"host +" : L"host ") + std::to_wstring(hours) + L" h" } });

            place(RGB(220, 60, 90), L"Display", {
                { L"Video memory", std::to_wstring(c.vramMb) + L" MB, VGA + VESA 2.0" },
                { L"File Manager", std::to_wstring(c.guiWidth) + L" x " + std::to_wstring(c.guiWidth == 1920 ? 1080 : (c.guiWidth == 1366 ? 768 : (c.guiWidth == 1280 ? 1024 : c.guiWidth * 3 / 4))) },
                { L"Console", ToWide(c.textMode) + L" text" } });
        }
        else
        {
            place(RGB(46, 160, 67), L"System", {
                { L"Base memory", SizeText(c.ramMb) + (c.ramMb > 3072 ? L" (above 3 GB needs PAE in the guest)" : L"") },
                { L"Disk", L"DimoboxOS.dmb" } });
        }

        place(RGB(90, 90, 90), L"Audio", {
            { L"Output", c.audio ? L"Enabled (44.1 kHz)" : L"Disabled" },
            { L"Sound card", !pc ? L"PC speaker only" : c.sound && c.hda ? L"Sound Blaster 16 + AdLib OPL2, Intel HD Audio" : c.hda ? L"Intel HD Audio" : c.sound ? L"Sound Blaster 16 + AdLib OPL2" : L"PC speaker only" } });

        if (pc)
        {
            place(RGB(30, 150, 160), L"Network", {
                { L"Adapter", !c.network ? L"not connected" : c.nic == "e1000" ? L"Intel PRO/1000 MT (e1000)" : c.nic == "ne2000" ? L"NE2000 / RTL8029 (PCI)" : L"Realtek RTL8139" },
                { L"Attached to", c.modem ? (c.network ? L"COM2 - PPP / NAT (dial 555)" : L"COM2 - offline") : c.network ? (c.networkMode=="tap" ? L"TAP" : L"User/NAT: 10.0.2.15, gateway 10.0.2.2") : L"-" },
                { L"Adapter 2", !c.network || c.nic2.empty() ? L"-" : c.nic2 == "e1000" ? L"Intel PRO/1000 MT (e1000)" : L"Realtek RTL8139" } });
        }

        SelectObject(dc, old);
    }


    LRESULT CALLBACK DetailsProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam)
    {
        switch (message)
        {
        case WM_ERASEBKGND:
            return 1;

        case WM_SIZE:
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;

        case WM_PAINT:
        {
            PAINTSTRUCT ps;
            HDC dc = BeginPaint(hwnd, &ps);

            RECT r;

            GetClientRect(hwnd, &r);

            // двойная буферизация: без мерцания
            HDC mem = CreateCompatibleDC(dc);
            HBITMAP bmp = CreateCompatibleBitmap(dc, std::max(1L, r.right), std::max(1L, r.bottom));
            HGDIOBJ oldBmp = SelectObject(mem, bmp);

            PaintDetails(hwnd, mem);

            BitBlt(dc, 0, 0, r.right, r.bottom, mem, 0, 0, SRCCOPY);

            SelectObject(mem, oldBmp);
            DeleteObject(bmp);
            DeleteDC(mem);

            EndPaint(hwnd, &ps);
            return 0;
        }
        }

        return DefWindowProcW(hwnd, message, wParam, lParam);
    }


    // кнопки панели доступны по состоянию выбранной ВМ
    void UpdateToolbar()
    {
        int index = SelectedVm();
        int state = index >= 0 ? VmState(gVms[index]) : -1;

        auto enable = [&](int id, bool on)
        {
            EnableWindow(GetDlgItem(gMain, id), on ? TRUE : FALSE);
        };

        enable(IdSettings, index >= 0);
        enable(IdStart, state == 0);
        enable(IdPause, state > 0);
        enable(IdReset, state > 0);
        enable(IdPowerOff, state > 0);
        enable(IdClone, state == 0);
        enable(IdDelete, state == 0);
    }


    void UpdateDetails()
    {
        InvalidateRect(gDetails, nullptr, FALSE);
        UpdateToolbar();
    }


    void RefreshList()
    {
        int selected = SelectedVm();

        SendMessageW(gList, LB_RESETCONTENT, 0, 0);

        for (size_t i = 0; i < gVms.size(); i++)
        {
            std::wstring name = ToWide(gVms[i].config.name);

            SendMessageW(gList, LB_ADDSTRING, 0, (LPARAM)name.c_str());
        }

        if (selected < 0 && !gVms.empty())
        {
            selected = 0;
        }

        if (selected >= 0 && selected < (int)gVms.size())
        {
            SendMessageW(gList, LB_SETCURSEL, selected, 0);
        }

        UpdateDetails();
    }


    // состояние запущенных ВМ (по таймеру)
    void RefreshStates()
    {
        InvalidateRect(gList, nullptr, FALSE);

        UpdateDetails();
    }



    // ============================================================
    // Выбор файлов
    // ============================================================

    bool OpenFileDialog(HWND owner, std::wstring& path, const wchar_t* filter)
    {
        wchar_t file[MAX_PATH] = {};

        wcsncpy_s(file, path.c_str(), _TRUNCATE);

        OPENFILENAMEW dialog{};

        dialog.lStructSize = sizeof(dialog);
        dialog.hwndOwner = owner;
        dialog.lpstrFilter = filter;
        dialog.lpstrFile = file;
        dialog.nMaxFile = MAX_PATH;
        dialog.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;

        if (!GetOpenFileNameW(&dialog))
        {
            return false;
        }

        path = file;
        return true;
    }


    bool SaveFileDialog(HWND owner, std::wstring& path, const wchar_t* filter, const wchar_t* extension)
    {
        wchar_t file[MAX_PATH] = {};

        wcsncpy_s(file, path.c_str(), _TRUNCATE);

        OPENFILENAMEW dialog{};

        dialog.lStructSize = sizeof(dialog);
        dialog.hwndOwner = owner;
        dialog.lpstrFilter = filter;
        dialog.lpstrFile = file;
        dialog.nMaxFile = MAX_PATH;
        dialog.lpstrDefExt = extension;
        dialog.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;

        if (!GetSaveFileNameW(&dialog))
        {
            return false;
        }

        path = file;
        return true;
    }


    const wchar_t* FloppyFilter = L"Floppy images (*.img;*.ima;*.vfd;*.flp)\0*.img;*.ima;*.vfd;*.flp\0All files\0*.*\0";
    const wchar_t* HddFilter = L"Hard disk images (*.ddi;*.vhd;*.img;*.vmdk;*.vdi;*.qcow2;*.qed;*.hdd;*.raw)\0*.ddi;*.vhd;*.img;*.vmdk;*.vdi;*.qcow2;*.qcow;*.qed;*.hdd;*.hds;*.raw\0All files\0*.*\0";
    const wchar_t* IsoFilter = L"CD/DVD images (*.iso;*.bin)\0*.iso;*.bin\0All files\0*.*\0";
    const wchar_t* NewDiskFilter = L"Dimobox disk (*.ddi)\0*.ddi\0VHD dynamic disk (*.vhd)\0*.vhd\0Raw disk image (*.img)\0*.img\0"
        L"VirtualBox disk (*.vdi)\0*.vdi\0VMware disk (*.vmdk)\0*.vmdk\0QEMU disk (*.qcow2)\0*.qcow2\0";
    const wchar_t* UefiFilter = L"UEFI firmware (*.fd;*.rom;*.bin)\0*.fd;*.rom;*.bin\0All files\0*.*\0";
    const wchar_t* BmpFilter = L"Bitmap pictures (*.bmp)\0*.bmp\0All files\0*.*\0";
    const wchar_t* RomFilter = L"BIOS images (*.rom;*.bin)\0*.rom;*.bin\0All files\0*.*\0";


    // до 2 ТБ (DDI); VHD — до 2040 ГБ, IMG — до 32 ГБ
    const unsigned int DiskSizes[] = { 256, 512, 1024, 2048, 4096, 8192, 16384, 32768, 65536, 131072, 262144,
        512000, 1048576, 2097152 };


    std::wstring SizeText(unsigned int mb)
    {
        if (mb >= 1048576)
        {
            return std::to_wstring(mb / 1048576) + L" TB";
        }

        return mb >= 1024 ? std::to_wstring(mb / 1024) + L" GB" : std::to_wstring(mb) + L" MB";
    }


    void SetFont(HWND control)
    {
        SendMessageW(control, WM_SETFONT, (WPARAM)gFont, TRUE);
    }


    // Строка на текущем языке прямо в коде: для новых надписей интерфейса
    // остальные языки (de, fr, es, pt, pl, tr, zh) — из словаря по английскому тексту
    const wchar_t* Tx(const wchar_t* en, const wchar_t* ru, const wchar_t* uk = nullptr)
    {
        int lang = Lang::Current();

        if (lang == 0) return en;
        if (lang == 1) return ru;

        const wchar_t* translated = Lang::TrW(en);
        bool found = wcscmp(translated, en) != 0;

        if (lang == 2) return uk ? uk : found ? translated : ru;

        return translated;
    }


    HWND Label(HWND parent, const wchar_t* text, int x, int y, int w)
    {
        HWND h = CreateWindowExW(0, L"STATIC", Lang::TrW(text), WS_CHILD | WS_VISIBLE | SS_ENDELLIPSIS, FX(x), FY(y), FW(w), FS(20), parent, nullptr, nullptr, nullptr);

        SetFont(h);

        return h;
    }


    HWND Edit(HWND parent, const std::wstring& text, int x, int y, int w)
    {
        HWND h = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", text.c_str(),
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL, FX(x), FY(y), FW(w), FS(24), parent, nullptr, nullptr, nullptr);

        SetFont(h);

        return h;
    }


    HWND Combo(HWND parent, int x, int y, int w, int id = 0)
    {
        HWND h = CreateWindowExW(0, L"COMBOBOX", L"",
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | CBS_DROPDOWNLIST | WS_VSCROLL,
            FX(x), FY(y), FW(w), FS(240), parent, (HMENU)(INT_PTR)id, nullptr, nullptr);

        SetFont(h);

        return h;
    }


    HWND Button(HWND parent, const wchar_t* text, int id, int x, int y, int w, int h = 24, DWORD style = 0)
    {
        // в форме настроек обычные кнопки рисует тема
        if (gFormOn && (style == 0 || style == BS_DEFPUSHBUTTON))
        {
            style = BS_OWNERDRAW;
        }

        HWND b = CreateWindowExW(0, L"BUTTON", Lang::TrW(text), WS_CHILD | WS_VISIBLE | WS_TABSTOP | style,
            FX(x), FY(y), FW(w), FS(h), parent, (HMENU)(INT_PTR)id, nullptr, nullptr);

        SetFont(b);

        return b;
    }


    std::wstring GetText(HWND control)
    {
        int n = GetWindowTextLengthW(control);

        std::wstring text((size_t)n + 1, L'\0');

        GetWindowTextW(control, text.data(), n + 1);

        text.resize((size_t)n);

        return text;
    }


    // модальный цикл для формы
    void RunModal(HWND owner, HWND form)
    {
        EnableWindow(owner, FALSE);

        ShowWindow(form, SW_SHOW);

        MSG msg;

        while (IsWindow(form) && GetMessageW(&msg, nullptr, 0, 0) > 0)
        {
            if (!IsDialogMessageW(form, &msg))
            {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
        }

        EnableWindow(owner, TRUE);

        SetForegroundWindow(owner);
    }


    // окно по центру владельца
    void CenterOn(HWND owner, int& x, int& y, int w, int h)
    {
        RECT r;

        GetWindowRect(owner, &r);

        x = r.left + (r.right - r.left - w) / 2;
        y = r.top + (r.bottom - r.top - h) / 2;
    }



    // ============================================================
    // Форма настроек ВМ
    // ============================================================

    // новый жёсткий диск: размер (0 — не создавать), формат, разметка, файловая система
    struct NewDiskSpec
    {
        unsigned int mb = 0;
        int format = 0;         // 0 — DDI, 1 — VHD, 2 — IMG
        int scheme = 0;         // 0 — без разметки, 1 — MBR, 2 — GPT
        int fs = 0;             // 0 — FAT32, 1 — FAT16, 2 — раздел для NTFS, 3 — без файловой системы
    };

    const wchar_t* DiskExtensions[6] = { L".ddi", L".vhd", L".img", L".vdi", L".vmdk", L".qcow2" };

    const wchar_t* TextModes[] = { L"80x25", L"80x50", L"80x60", L"100x37", L"128x48", L"132x25", L"132x50", L"132x60" };

    // ширина экрана оболочки Dimobox Core: 1280 — 1280x1024, 1366 — 1366x768 и 1920 — 1920x1080 (16:9)
    const unsigned int GuiWidths[] = { 640, 800, 1024, 1280, 1366, 1920 };

    const unsigned int LogoDelays[] = { 1000, 2000, 3000, 5000, 10000 };


    // проверка размера и формата нового диска; пустая строка — всё хорошо
    std::string CheckDisk(const NewDiskSpec& d)
    {
        if (d.mb == 0)
        {
            return "";
        }

        if (d.format == 1 && d.mb > 2040u * 1024)
        {
            return "VHD disks are limited to 2040 GB. Choose DDI for larger disks.";
        }

        if (d.format == 2 && d.mb > 32u * 1024)
        {
            return "Raw IMG disks take all their space at once; up to 32 GB. Choose DDI or VHD for larger disks.";
        }

        if (d.scheme > 0 && d.fs == 1 && d.mb > 2048)
        {
            return "FAT16 partitions are limited to 2 GB. Choose FAT32 or an NTFS partition.";
        }

        if (d.scheme > 0 && d.fs == 0 && d.mb < 64)
        {
            return "FAT32 needs a disk of at least 64 MB.";
        }

        return "";
    }


    void FillCombo(HWND combo, std::initializer_list<const wchar_t*> items, int selected);
    void Check(HWND box, bool on);
#include "LegacyStorage.inl"

    struct FormState
    {
        VmConfig* config = nullptr;
        bool running = false;
        bool accepted = false;
        std::string presetTitle;        // выбранная готовая конфигурация: от неё значок машины
        int uiPage = 0;                 // раздел слева и плавное движение его подсветки
        float uiPill = 0;

        NewDiskSpec newDisk;

        HWND tabs = nullptr;
        std::vector<HWND> pages[7];

        HWND name = nullptr;
        HWND machine = nullptr;
        HWND audio = nullptr;
        HWND ram = nullptr;
        HWND boot[3] = {};
        HWND vram = nullptr;
        HWND vga = nullptr;         // видеокарта: стандартная VGA/VESA или Cirrus Logic GD5446
        HWND voodoo = nullptr;      // 3dfx Voodoo — 3D для игр Windows 95/98
        HWND guiRes = nullptr;
        HWND textMode = nullptr;
        HWND sata = nullptr;
        HWND legacyButton = nullptr;
        LegacyStorage legacy;
        fs::path vmFolder;
        int savedController = -1;
        HWND floppy = nullptr;
        HWND hdd = nullptr;
        HWND cdrom = nullptr;
        HWND shared = nullptr;
        HWND diskSize = nullptr;
        HWND diskFormat = nullptr;
        HWND diskScheme = nullptr;
        HWND diskFs = nullptr;
        HWND biosRom = nullptr;
        HWND secure = nullptr;
        HWND logo = nullptr;
        HWND logoDelay = nullptr;
        HWND numLock = nullptr;
        HWND hostClock = nullptr;
        HWND date = nullptr;
        HWND time = nullptr;
        HWND sse = nullptr;
        HWND acpi = nullptr;
        HWND fastMode = nullptr;
        HWND bootHle = nullptr;
        HWND disableHpet = nullptr, disableTsc = nullptr, multiThread = nullptr;
        HWND x64 = nullptr;
        HWND jit = nullptr;
        HWND hwAccel = nullptr;
        HWND pae = nullptr;         // PAE/NX у 32-битного процессора
        HWND ioapic = nullptr;      // I/O APIC в таблицах ACPI
        HWND cpuLimit = nullptr;    // предел нагрузки процессора хоста
        HWND cpus = nullptr;        // число процессоров гостя (1–4)
        HWND preset = nullptr;
        HWND firmware = nullptr;
        HWND uefiImage = nullptr;
        HWND sound = nullptr;
        HWND hda = nullptr;
        HWND network = nullptr;
        HWND netMode = nullptr, netNic = nullptr, dns = nullptr, forward = nullptr, forwardBind = nullptr, tap = nullptr;
        std::vector<PcTapAdapter> tapAdapters;
        HWND e1000 = nullptr;
        HWND nic2 = nullptr;       // вторая сетевая карта
        HWND ac97 = nullptr;
        std::string nic;
        HWND logoImage = nullptr;

        bool forgetKeys = false;

        std::vector<HWND> pcOnly;
    };


    void UpdatePcFields(FormState* state)
    {
        bool pc = SendMessageW(state->machine, CB_GETCURSEL, 0, 0) == 1;

        for (HWND field : state->pcOnly)
        {
            EnableWindow(field, pc ? TRUE : FALSE);
        }
        EnableWindow(state->legacyButton, pc && !state->running);
        EnableWindow(state->sata, pc && !state->running && !state->legacy.isa);
        // Только представление контроллера меняется на IDE. Выбор PCI остаётся в конфигурации.
        if (state->legacy.isa && state->savedController < 0)
        {
            state->savedController = (int)SendMessageW(state->sata, CB_GETCURSEL, 0, 0);
            SendMessageW(state->sata, CB_ADDSTRING, 0, (LPARAM)L"IDE (ISA)");
            SendMessageW(state->sata, CB_SETCURSEL, 2, 0);
        }
        else if (!state->legacy.isa && state->savedController >= 0)
        {
            SendMessageW(state->sata, CB_DELETESTRING, 2, 0);
            SendMessageW(state->sata, CB_SETCURSEL, state->savedController, 0);
            state->savedController = -1;
        }

        bool own = SendMessageW(state->hostClock, BM_GETCHECK, 0, 0) != BST_CHECKED;

        EnableWindow(state->date, pc && own ? TRUE : FALSE);
        EnableWindow(state->time, pc && own ? TRUE : FALSE);
    }


    void ShowPage(FormState* state, int page)
    {
        for (int i = 0; i < 7; i++)
        {
            for (HWND h : state->pages[i])
            {
                ShowWindow(h, i == page ? SW_SHOW : SW_HIDE);
            }
        }
    }


    void FillCombo(HWND combo, std::initializer_list<const wchar_t*> items, int selected)
    {
        for (const wchar_t* item : items)
        {
            SendMessageW(combo, CB_ADDSTRING, 0, (LPARAM)Lang::TrW(item));
        }

        SendMessageW(combo, CB_SETCURSEL, selected, 0);
    }


    int BootIndex(const std::string& key)
    {
        return key == "hdd" ? 1 : (key == "cd" ? 2 : 0);
    }


    // выбрать в списке значение (индекс по таблице)
    template <class T>
    void SelectValue(HWND combo, const T* values, unsigned count, unsigned value, int offset = 0)
    {
        for (unsigned i = 0; i < count; i++)
        {
            if (values[i] == value)
            {
                SendMessageW(combo, CB_SETCURSEL, i + offset, 0);
                return;
            }
        }
    }


    void Check(HWND box, bool on)
    {
        SendMessageW(box, BM_SETCHECK, on ? BST_CHECKED : BST_UNCHECKED, 0);
    }


    // шаблон гостевой ОС: память, видео, ACPI, SSE, новый диск, порядок загрузки
    void ApplyPreset(HWND hwnd, FormState* s, int preset)
    {
        if (preset <= 0)
        {
            return;
        }

        struct Preset
        {
            unsigned ram, vram, diskMb;
            int format, scheme, fs;         // как в списках Storage
            bool acpi, sse;
            int boot0, boot1, boot2;        // 0 дискета, 1 диск, 2 CD
            unsigned gui;
            const wchar_t* note;
            bool x64 = true;
        };

        static const Preset presets[] =
        {
            { 16, 4, 512, 2, 1, 1, false, false, 0, 2, 1, 640, L"DOS: put the install floppy in A: (or the CD) and boot." },
            { 128, 16, 4096, 0, 1, 0, false, false, 2, 1, 0, 800, L"Windows 98: boot from the CD, FDISK is not needed (disk is FAT32 already)." },
            { 512, 32, 16384, 0, 1, 2, true, true, 2, 1, 0, 1024, L"Windows XP: boot from the CD; Setup formats the prepared partition (NTFS)." },
            { 2048, 64, 32768, 0, 1, 2, true, true, 2, 1, 0, 1024,
                L"Windows 7 (32-bit): boot from the DVD. Very slow on the interpreter; installation may stop - see the guide." },
            { 4096, 64, 65536, 0, 1, 2, true, true, 2, 1, 0, 1024,
                L"Windows 8.1/10 (32-bit): needs SSE2 and NX (enabled). Experimental - installation may stop." },
            { 4096, 64, 65536, 0, 2, 2, true, true, 2, 1, 0, 1024,
                L"Windows 11 (64-bit): x86-64 CPU is ready, but Windows 11 also wants UEFI, TPM 2.0 and Secure Boot. Use the LabConfig bypass in Setup. Very experimental." },
            { 4096, 64, 65536, 0, 1, 2, true, true, 2, 1, 0, 1024,
                L"Windows 7/8.1/10 (64-bit) with BIOS boot: x86-64 CPU (long mode), SSE2, NX, ACPI. Experimental - installation may stop." },
            { 512, 32, 16384, 0, 1, 2, false, true, 2, 1, 0, 1024,
                L"Windows 2000: ACPI is off (with ACPI the Windows 2000 HAL stops with a black screen); disk and CD as for XP." },
            { 64, 4, 2048, 0, 1, 1, false, false, 0, 2, 1, 800,
                L"Windows 95: the CD is not bootable - boot a Windows 95/98 boot floppy in A:, then run Setup from the CD. FAT16 disk." },
            { 256, 16, 8192, 0, 1, 0, false, false, 2, 1, 0, 800, L"Windows ME: boot from the CD (or a boot floppy); disk is FAT32 already." },
            { 2048, 64, 32768, 0, 1, 3, true, true, 2, 1, 0, 1024,
                L"Linux (64-bit): boot from the ISO; the installer partitions the empty disk itself. VT-x makes it much faster." },
            { 4096, 64, 32768, 0, 1, 2, true, true, 2, 1, 0, 1024,
                L"Windows 8 / 8.1 (64-bit): x86-64, SSE2, NX, ACPI, HD Audio, Intel e1000 network (driver built in). Boot from the DVD; Setup formats the prepared disk. VT-x makes it much faster." },
            { 4096, 64, 32768, 0, 1, 3, true, true, 2, 1, 0, 1024, L"Профиль оборудования: выберите установочный ISO отдельно. Полный запуск этой системы не проверен.", true },
            { 4096, 64, 32768, 0, 1, 3, true, true, 2, 1, 0, 1024, L"Профиль оборудования: выберите установочный ISO отдельно. Полный запуск этой системы не проверен.", true },
            { 2048, 64, 32768, 0, 1, 3, true, true, 2, 1, 0, 1024, L"Профиль оборудования: выберите установочный ISO отдельно. Полный запуск этой системы не проверен.", true },
            { 2048, 64, 32768, 0, 1, 3, true, true, 2, 1, 0, 1024, L"Профиль оборудования: выберите установочный ISO отдельно. Полный запуск этой системы не проверен.", true },
            { 4096, 64, 65536, 0, 1, 3, true, true, 2, 1, 0, 1024, L"Профиль оборудования: выберите установочный ISO отдельно. Полный запуск этой системы не проверен.", true },
            { 2048, 64, 32768, 0, 1, 3, true, true, 2, 1, 0, 1024, L"Профиль оборудования: выберите установочный ISO отдельно. Полный запуск этой системы не проверен.", true },
            { 4096, 64, 32768, 0, 1, 3, true, true, 2, 1, 0, 1024, L"Профиль оборудования: выберите установочный ISO отдельно. Полный запуск этой системы не проверен.", true },
            { 4096, 64, 65536, 0, 1, 3, true, true, 2, 1, 0, 1024, L"Профиль оборудования: выберите установочный ISO отдельно. Полный запуск этой системы не проверен.", true },
            { 512, 64, 8192, 0, 1, 3, true, true, 2, 1, 0, 1024, L"Профиль оборудования: выберите установочный ISO отдельно. Полный запуск этой системы не проверен.", true },
            { 2048, 64, 32768, 0, 1, 3, true, true, 2, 1, 0, 1024, L"Профиль оборудования: выберите установочный ISO отдельно. Полный запуск этой системы не проверен.", true },
            { 2048, 64, 32768, 0, 1, 3, true, true, 2, 1, 0, 1024, L"Профиль оборудования: выберите установочный ISO отдельно. Полный запуск этой системы не проверен.", true },
            { 4096, 64, 65536, 0, 1, 3, true, true, 2, 1, 0, 1024, L"Профиль оборудования: выберите установочный ISO отдельно. Полный запуск этой системы не проверен.", true },
            { 1024, 64, 8192, 0, 1, 3, true, true, 2, 1, 0, 1024, L"Профиль оборудования: выберите установочный ISO отдельно. Полный запуск этой системы не проверен.", true },
            { 2048, 64, 16384, 0, 1, 3, true, true, 2, 1, 0, 1024, L"Профиль оборудования: выберите установочный ISO отдельно. Полный запуск этой системы не проверен. Нужен ISO для x86/x86-64, не прошивка ARM. Если графика не запускается, попробуйте VESA/software rendering в меню загрузки гостя.", false },
            { 2048, 64, 32768, 0, 1, 3, true, true, 2, 1, 0, 1024, L"Профиль оборудования: выберите установочный ISO отдельно. Полный запуск этой системы не проверен. Нужен ISO для x86/x86-64, не прошивка ARM. Если графика не запускается, попробуйте VESA/software rendering в меню загрузки гостя.", true },
            { 4096, 64, 65536, 0, 1, 3, true, true, 2, 1, 0, 1024, L"Профиль оборудования: выберите установочный ISO отдельно. Полный запуск этой системы не проверен. Нужен ISO для x86/x86-64, не прошивка ARM. Если графика не запускается, попробуйте VESA/software rendering в меню загрузки гостя.", true },
            { 2048, 64, 32768, 0, 1, 3, true, true, 2, 1, 0, 1024, L"Профиль оборудования: выберите установочный ISO отдельно. Полный запуск этой системы не проверен.", true },
        };

        const Preset& p = presets[std::min(preset - 1, (int)(sizeof(presets) / sizeof(presets[0])) - 1)];

        SendMessageW(s->machine, CB_SETCURSEL, 1, 0);

        SelectValue(s->ram, VmConfig::RamChoices, VmConfig::RamChoiceCount, p.ram);
        SelectValue(s->vram, VmConfig::VramChoices, VmConfig::VramChoiceCount, p.vram);
        SelectValue(s->guiRes, GuiWidths, 6, p.gui);

        // новый диск, только если диск ещё не подключён
        if (GetText(s->hdd).empty())
        {
            SelectValue(s->diskSize, DiskSizes, (unsigned)(sizeof(DiskSizes) / sizeof(DiskSizes[0])), p.diskMb, 1);
            SendMessageW(s->diskFormat, CB_SETCURSEL, p.format, 0);
            SendMessageW(s->diskScheme, CB_SETCURSEL, p.scheme, 0);
            SendMessageW(s->diskFs, CB_SETCURSEL, p.fs, 0);
        }

        SendMessageW(s->boot[0], CB_SETCURSEL, p.boot0, 0);
        SendMessageW(s->boot[1], CB_SETCURSEL, p.boot1, 0);
        SendMessageW(s->boot[2], CB_SETCURSEL, p.boot2, 0);

        Check(s->acpi, p.acpi);
        Check(s->x64, p.x64);
        Check(s->sound, true);
        bool modern = (preset >= 4 && preset <= 7) || preset >= 11;     // Windows 7 и новее, Linux
        bool old = preset <= 2 || preset == 9 || preset == 10;         // DOS, Windows 95/98/ME

        Check(s->hda, modern);
        SendMessageW(s->vga, CB_SETCURSEL, (preset == 2 || preset == 3 || preset == 8 || preset == 9 || preset == 10) ? 1 : 0, 0);
        SendMessageW(s->netMode,CB_SETCURSEL,1,0);
        Check(s->e1000, modern);         // драйвер e1000 встроен
        s->nic = modern ? "e1000" : (old ? "ne2000" : "rtl8139");
        SendMessageW(s->netNic,CB_SETCURSEL,modern?2:old?1:0,0);
        SendMessageW(s->firmware, CB_SETCURSEL, 0, 0);
        Check(s->sse, p.sse);

        UpdatePcFields(s);

        s->presetTitle = ToUtf8(GetText(s->preset));

        MessageBoxW(hwnd, p.note, L"Guest OS template", MB_OK | MB_ICONINFORMATION);
    }


    // Оформление формы настроек: DimoboxUi.inl
    const UINT_PTR FormPillTimer = 9;
    const int FormRail = 160, FormClientW = 860, FormClientH = 470;

    void UiFormSetup(HWND form);
    void UiFormPaint(HWND form, int page, float pill, const std::wstring& title);
    LRESULT UiFormColor(HDC dc, bool field);
    void UiFormButton(const DRAWITEMSTRUCT* item);
    int UiFormRailHit(int x, int y);

    LRESULT CALLBACK FormProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam)
    {
        FormState* state = (FormState*)GetWindowLongPtrW(hwnd, GWLP_USERDATA);

        switch (message)
        {
        case WM_CREATE:
        {
            CREATESTRUCTW* create = (CREATESTRUCTW*)lParam;

            state = (FormState*)create->lpCreateParams;

            SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)state);

            VmConfig& c = *state->config;

            state->tabs = CreateWindowExW(0, WC_TABCONTROLW, L"", WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS | WS_TABSTOP,
                10, 10, 594, 420, hwnd, (HMENU)(INT_PTR)IdTabs, nullptr, nullptr);

            // вкладки только хранят текущий раздел: на экране их заменяет полоса слева
            ShowWindow(state->tabs, SW_HIDE);
            SetFont(state->tabs);

            const wchar_t* tabNames[7] = { L"General", L"System", L"Display", L"Storage", L"BIOS", L"Network", L"Compatibility" };

            for (int i = 0; i < 7; i++)
            {
                TCITEMW item{};

                item.mask = TCIF_TEXT;
                item.pszText = (LPWSTR)Lang::TrW(tabNames[i]);

                SendMessageW(state->tabs, TCM_INSERTITEMW, i, (LPARAM)&item);
            }

            int page = 0;

            auto add = [&](HWND h) { state->pages[page].push_back(h); return h; };
            auto pcAdd = [&](HWND h) { state->pages[page].push_back(h); state->pcOnly.push_back(h); return h; };

            const int L = 30, T = 50;

            // ---- General ----
            page = 0;
            add(Label(hwnd, L"Name:", L, T, 300));
            state->name = add(Edit(hwnd, ToWide(c.name), L, T + 20, 540));
            add(Label(hwnd, L"Type:", L, T + 60, 200));
            state->machine = add(Combo(hwnd, L, T + 80, 220, IdMachine));
            FillCombo(state->machine, { L"DimoboxOS", L"PC (x86)" }, c.IsPc() ? 1 : 0);

            add(Label(hwnd, Tx(L"Ready-made setup for an OS:", L"Готовая конфигурация под систему:", L"Готова конфігурація під систему:"), L + 240, T + 60, 400));
            state->preset = add(Combo(hwnd, L + 240, T + 80, 400, IdPreset));
            FillCombo(state->preset, { L"(keep my settings)", L"MS-DOS 6.22 / FreeDOS", L"Windows 98",
                L"Windows XP", L"Windows 7 (32-bit)", L"Windows 8.1 / 10 (32-bit)", L"Windows 11 (64-bit, experimental)",
                L"Windows 7 / 8.1 / 10 (64-bit)", L"Windows 2000", L"Windows 95", L"Windows ME", L"Linux (64-bit)", L"Windows 8 / 8.1 (64-bit)",
                L"Ubuntu 24.04 LTS", L"Linux Mint Cinnamon", L"Linux Mint Xfce", L"Debian", L"Fedora Workstation", L"Arch Linux", L"Manjaro", L"openSUSE", L"Alpine Linux", L"Lubuntu 24.04 LTS", L"Xubuntu 24.04 LTS", L"Zorin OS", L"Puppy Linux (x86-64)", L"Android-x86 (32-bit)", L"Android-x86 (64-bit)", L"Bliss OS (x86-64, экспериментально)", L"FreeBSD (x86-64, экспериментально)" }, 0);
            state->audio = add(Button(hwnd, L"Audio: PC speaker (beeps, File Manager music)", 0, L, T + 124, 400, 24, BS_AUTOCHECKBOX));
            SendMessageW(state->audio, BM_SETCHECK, c.audio ? BST_CHECKED : BST_UNCHECKED, 0);
            add(Label(hwnd, L"PC (x86): IBM PC compatible machine with BIOS, for DOS, Windows and Linux.", L, T + 170, 540));
            add(Label(hwnd, L"DimoboxOS: the own processor and operating system of Dimobox.", L, T + 190, 540));
            add(Label(hwnd, state->running
                ? L"The VM is running: floppy and CD change now, other settings after restart."
                : L"Floppy and CD can also be changed while the VM is running.", L, T + 212, 540));

            state->sound = pcAdd(Button(hwnd, L"Sound card: Sound Blaster 16 + AdLib (DOS, Windows 95/98/XP)",
                0, L, T + 240, 540, 24, BS_AUTOCHECKBOX));
            SendMessageW(state->sound, BM_SETCHECK, c.sound ? BST_CHECKED : BST_UNCHECKED, 0);

            state->hda = pcAdd(Button(hwnd, L"Sound card: Intel HD Audio (Windows Vista/7/8/10, Linux)",
                0, L, T + 264, 540, 24, BS_AUTOCHECKBOX));
            SendMessageW(state->hda, BM_SETCHECK, c.hda ? BST_CHECKED : BST_UNCHECKED, 0);

            pcAdd(Label(hwnd, L"Сетевые карты, DNS и порты настраиваются в разделе «Сеть».", L, T + 318, 540));

            state->ac97 = pcAdd(Button(hwnd, L"Sound card: AC'97 (Windows XP - built-in driver, Windows 98, Linux)",
                0, L, T + 288, 540, 24, BS_AUTOCHECKBOX));
            SendMessageW(state->ac97, BM_SETCHECK, c.ac97 ? BST_CHECKED : BST_UNCHECKED, 0);

            page = 5;
            pcAdd(Label(hwnd,L"Режим подключения",L,T,250));
            state->netMode=pcAdd(Combo(hwnd,L,T+22,540));
            FillCombo(state->netMode,{L"None — сетевая карта не подключена",L"User — встроенный роутер (NAT)",L"TAP — установленный адаптер Windows",L"COM2 - PPP / NAT (dial 555)",L"COM2 - offline"},c.modem ? (c.network && c.networkMode=="user"?3:4) : !c.network || c.networkMode=="none"?0:c.networkMode=="tap"?2:1);
            pcAdd(Label(hwnd,L"Сетевая карта",L,T+56,250));
            state->netNic=pcAdd(Combo(hwnd,L,T+78,540));
            FillCombo(state->netNic,{L"Realtek RTL8139",L"NE2000 / RTL8029",L"Intel PRO/1000 (e1000)"},c.nic=="ne2000"?1:c.nic=="e1000"?2:0);
            pcAdd(Label(hwnd,L"Вторая карта (отдельный User/NAT)",L,T+112,280));
            state->nic2=pcAdd(Combo(hwnd,L+290,T+108,250));
            FillCombo(state->nic2,{L"нет",L"Realtek RTL8139",L"Intel PRO/1000"},c.nic2=="rtl8139"?1:c.nic2=="e1000"?2:0);
            pcAdd(Label(hwnd,L"DNS IPv4 (пусто — автоматически)",L,T+144,280));
            state->dns=pcAdd(Edit(hwnd,ToWide(c.dnsServer),L+300,T+140,240));
            pcAdd(Label(hwnd,L"Перенаправление: tcp:порт_ПК:порт_ВМ;udp:порт_ПК:порт_ВМ",L,T+180,540));
            state->forward=pcAdd(Edit(hwnd,ToWide(c.hostForward),L,T+202,540));
            pcAdd(Label(hwnd,L"Например tcp:8080:80. Адрес ВМ в User: 10.0.2.15",L,T+236,540));
            pcAdd(Label(hwnd,L"Слушать порты на адресе",L,T+260,260));
            state->forwardBind=pcAdd(Edit(hwnd,ToWide(c.forwardBind),L+300,T+256,240));
            pcAdd(Label(hwnd,L"127.0.0.1 — только этот ПК; 0.0.0.0 — все интерфейсы",L,T+288,540));
            pcAdd(Label(hwnd,L"Адаптер TAP (только для режима TAP)",L,T+320,540));
            state->tap=pcAdd(Combo(hwnd,L,T+342,540));
            state->tapAdapters=PcTapAdapters();
            SendMessageW(state->tap,CB_ADDSTRING,0,(LPARAM)L"Выберите установленный TAP-Windows адаптер");
            SendMessageW(state->tap,CB_SETCURSEL,0,0);
            for(size_t n=0;n<state->tapAdapters.size();n++)
            {
                auto title=ToWide(state->tapAdapters[n].name+" "+state->tapAdapters[n].id);
                SendMessageW(state->tap,CB_ADDSTRING,0,(LPARAM)title.c_str());
                if(state->tapAdapters[n].id==c.tapAdapter)SendMessageW(state->tap,CB_SETCURSEL,n+1,0);
            }
            pcAdd(Label(hwnd,L"TAP требует настроенного адаптера/моста Windows. DNS и порты — только User.",L,T+378,540));

            // ---- System ----
            page = 1;
            add(Label(hwnd, L"Base memory:", L, T, 200));
            state->ram = add(Combo(hwnd, L, T + 20, 160));

            for (unsigned int i = 0; i < VmConfig::RamChoiceCount; i++)
            {
                std::wstring text = SizeText(VmConfig::RamChoices[i]);

                SendMessageW(state->ram, CB_ADDSTRING, 0, (LPARAM)text.c_str());

                if (VmConfig::RamChoices[i] == c.ramMb)
                {
                    SendMessageW(state->ram, CB_SETCURSEL, i, 0);
                }
            }

            add(Label(hwnd, L"Processor:  Dimobox x86, P6 family (CPUID 652h)", L, T + 60, 540));
            add(Label(hwnd, L"PAE (36-bit, RAM above 4 GB), NX, SYSENTER, FXSAVE, CMOV, x87; up to 16 GB RAM.", L, T + 80, 560));

            std::vector<std::string> order = BootOrderOf(c);

            add(Label(hwnd, L"Boot order:", L, T + 120, 200));

            for (int i = 0; i < 3; i++)
            {
                std::wstring label = L"#" + std::to_wstring(i + 1);

                pcAdd(Label(hwnd, label.c_str(), L, T + 146 + i * 32, 30));
                state->boot[i] = pcAdd(Combo(hwnd, L + 34, T + 142 + i * 32, 180));
                FillCombo(state->boot[i], { L"Floppy", L"Hard disk", L"CD/DVD" }, BootIndex(order[i]));
            }

            // как в VirtualBox: PAE/NX, I/O APIC, предел нагрузки процессора
            pcAdd(Label(hwnd, L"Processor features:", L + 250, T + 120, 300));
            state->pae = pcAdd(Button(hwnd, L"Enable PAE/NX", 0, L + 250, T + 142, 150, 24, BS_AUTOCHECKBOX));
            SendMessageW(state->pae, BM_SETCHECK, c.pae ? BST_CHECKED : BST_UNCHECKED, 0);
            // SMP: каждый процессор гостя — свой поток на своём ядре хоста (нужны ACPI + APIC)
            pcAdd(Label(hwnd, L"Processors:", L + 410, T + 146, 90));
            state->cpus = pcAdd(Combo(hwnd, L + 500, T + 142, 60));
            FillCombo(state->cpus, { L"1", L"2", L"3", L"4" }, (int)std::min(std::max(c.cpus, 1u), 4u) - 1);
            state->ioapic = pcAdd(Button(hwnd, L"Enable I/O APIC", 0, L + 250, T + 168, 150, 24, BS_AUTOCHECKBOX));
            SendMessageW(state->ioapic, BM_SETCHECK, c.ioapic ? BST_CHECKED : BST_UNCHECKED, 0);
            pcAdd(Label(hwnd, L"Execution cap:", L + 250, T + 202, 150));
            state->cpuLimit = pcAdd(Combo(hwnd, L + 410, T + 198, 100));
            FillCombo(state->cpuLimit, { L"25%", L"50%", L"75%", L"100%" }, c.cpuLimit <= 25 ? 0 : (c.cpuLimit <= 50 ? 1 : (c.cpuLimit <= 75 ? 2 : 3)));

            state->sse = pcAdd(Button(hwnd, L"Report SSE/SSE2 in CPUID (needed by Windows 8/10 and by Windows 7 installers built on them)",
                0, L, T + 246, 560, 24, BS_AUTOCHECKBOX));
            SendMessageW(state->sse, BM_SETCHECK, c.sse ? BST_CHECKED : BST_UNCHECKED, 0);

            state->acpi = pcAdd(Button(hwnd, L"ACPI + APIC (needed by Windows Vista, 7, 8, 10; turn off for very old OSes)",
                0, L, T + 272, 560, 24, BS_AUTOCHECKBOX));
            SendMessageW(state->acpi, BM_SETCHECK, c.acpi ? BST_CHECKED : BST_UNCHECKED, 0);

            state->x64 = pcAdd(Button(hwnd, L"x86-64 processor (long mode: 64-bit Windows 7/10, Linux x64)",
                0, L, T + 298, 560, 24, BS_AUTOCHECKBOX));
            SendMessageW(state->x64, BM_SETCHECK, c.x64 ? BST_CHECKED : BST_UNCHECKED, 0);

            state->jit = pcAdd(Button(hwnd, L"JIT: fast processor (turn off if the VM crashes; 3-4 times slower)",
                0, L, T + 324, 560, 24, BS_AUTOCHECKBOX));
            SendMessageW(state->jit, BM_SETCHECK, c.jit ? BST_CHECKED : BST_UNCHECKED, 0);

            // Windows Hypervisor Platform: код гостя на настоящем процессоре (как VMware / VirtualBox)
            state->hwAccel = pcAdd(Button(hwnd, L"Hardware virtualization VT-x / AMD-V (as fast as VMware)",
                0, L, T + 350, 470, 24, BS_AUTOCHECKBOX));
            SendMessageW(state->hwAccel, BM_SETCHECK, c.hwAccel ? BST_CHECKED : BST_UNCHECKED, 0);

            // включён ли гипервизор в самой Windows; нет — кнопка включения (с предупреждением)
            if (HypervisorReady())
            {
                pcAdd(Label(hwnd, L"Windows: ready", L + 480, T + 354, 170));
            }
            else
            {
                pcAdd(Button(hwnd, L"Turn on in Windows...", IdEnableHv, L + 480, T + 350, 170));
            }

            page=6;
            pcAdd(Label(hwnd,L"Эти параметры применяются при полной перезагрузке гостевой ОС.",L,T,560));
            state->multiThread=pcAdd(Button(hwnd,L"Многопоточная эмуляция (для CPU Cores больше 1)",0,L,T+34,560,24,BS_AUTOCHECKBOX));
            SendMessageW(state->multiThread,BM_SETCHECK,c.multiThread?BST_CHECKED:BST_UNCHECKED,0);
            pcAdd(Label(hwnd,L"Выберите CPU Cores в разделе «Система». Нужны ACPI и I/O APIC.",L,T+70,560));
            state->disableHpet=pcAdd(Button(hwnd,L"Отключить HPET",0,L,T+110,540,24,BS_AUTOCHECKBOX));
            SendMessageW(state->disableHpet,BM_SETCHECK,c.hpetEnabled?BST_UNCHECKED:BST_CHECKED,0);
            state->disableTsc=pcAdd(Button(hwnd,L"Отключить TSC (не для Windows 7+)",0,L,T+146,540,24,BS_AUTOCHECKBOX));
            SendMessageW(state->disableTsc,BM_SETCHECK,c.tscEnabled?BST_UNCHECKED:BST_CHECKED,0);

            state->fastMode = pcAdd(Button(hwnd, Tx(L"Fast mode", L"Быстрый режим", L"Швидкий режим"),
                0, L, T + 196, 540, 24, BS_AUTOCHECKBOX));
            Check(state->fastMode, c.fastMode);
            pcAdd(Label(hwnd, Tx(L"Uses WHPX when compatible, otherwise JIT.",
                L"Выбирает WHPX при совместимости, иначе JIT.", L"Вибирає WHPX за сумісності, інакше JIT."), L, T + 228, 560));

            state->bootHle = pcAdd(Button(hwnd, Tx(L"Boot acceleration (HLE)", L"Ускорение загрузки (HLE)", L"Прискорення завантаження (HLE)"),
                0, L, T + 264, 540, 24, BS_AUTOCHECKBOX));
            Check(state->bootHle, c.bootHle);
            pcAdd(Label(hwnd, Tx(L"Experimental. Runs supported operations natively",
                L"Экспериментальный режим. Совместимые операции выполняются нативно",
                L"Експериментальний режим. Сумісні операції виконуються нативно"), L, T + 296, 630));
            pcAdd(Label(hwnd, Tx(L"when the guest OS starts without a snapshot.",
                L"при запуске гостевой ОС без снимка.", L"під час запуску гостьової ОС без знімка."), L, T + 318, 630));

            // ---- Display ----
            page = 2;
            add(Label(hwnd, L"Video memory:", L, T, 200));
            state->vram = add(Combo(hwnd, L, T + 20, 160));

            for (unsigned int i = 0; i < VmConfig::VramChoiceCount; i++)
            {
                std::wstring text = std::to_wstring(VmConfig::VramChoices[i]) + L" MB";

                SendMessageW(state->vram, CB_ADDSTRING, 0, (LPARAM)text.c_str());

                if (VmConfig::VramChoices[i] == c.vramMb)
                {
                    SendMessageW(state->vram, CB_SETCURSEL, i, 0);
                }
            }

            add(Label(hwnd, L"Video card:", L + 200, T, 300));
            state->vga = pcAdd(Combo(hwnd, L + 200, T + 20, 440));
            SendMessageW(state->vga, CB_SETDROPPEDWIDTH, FS(660), 0);
            FillCombo(state->vga, { L"Standard VGA / VESA (Windows 7+, Linux, DOS)", L"Cirrus Logic GD5446 (Windows 95/98/ME/2000/XP)",
                L"virtio-gpu (Linux: any resolution; 3D later)", L"VMware SVGA II (Windows 95/98: driver on Guest Additions CD; Linux)",
                L"VMware SVGA 3D (Windows Vista/7/8/10: run DimoboxTools from the Guest Additions CD; Direct3D 9 games on Windows 7)",
                L"Dimobox GPU (own video card, early version: 2D; guest driver later)" },
                c.vga == "cirrus" ? 1 : c.vga == "virtio" ? 2 : c.vga == "vmsvga" ? 3 : c.vga == "vmsvga3d" ? 4 : c.vga == "dimobox" ? 5 : 0);
            state->voodoo = pcAdd(Button(hwnd, L"3dfx Voodoo (3D for Windows 95/98 games)", 0, L, T + 290, 540, 24, BS_AUTOCHECKBOX));
            SendMessageW(state->voodoo, BM_SETCHECK, c.voodoo ? BST_CHECKED : BST_UNCHECKED, 0);

            add(Label(hwnd, L"Dimobox Core File Manager resolution (32-bit color):", L, T + 64, 500));
            state->guiRes = pcAdd(Combo(hwnd, L, T + 84, 160));

            int res = 1;

            for (int i = 0; i < static_cast<int>(std::size(GuiWidths)); i++)
            {
                res = GuiWidths[i] == c.guiWidth ? i : res;
            }

            if (c.guiWidth == 1280 && c.guiHeight == 800)
            {
                res = 6;
            }

            FillCombo(state->guiRes, { L"640 x 480", L"800 x 600", L"1024 x 768", L"1280 x 1024", L"1366 x 768 (16:9)", L"1920 x 1080 (16:9)",
                L"1280 x 800 (16:10, tablet)" }, res);

            add(Label(hwnd, L"Dimobox Core console text mode:", L, T + 128, 500));
            state->textMode = pcAdd(Combo(hwnd, L, T + 148, 160));

            int mode = 0;

            for (int i = 0; i < 8; i++)
            {
                SendMessageW(state->textMode, CB_ADDSTRING, 0, (LPARAM)TextModes[i]);

                if (ToWide(c.textMode) == TextModes[i])
                {
                    mode = i;
                }
            }

            SendMessageW(state->textMode, CB_SETCURSEL, mode, 0);

            add(Label(hwnd, L"Both can also be changed inside the VM with the mode command.", L, T + 192, 540));

            add(Label(hwnd, L"Boot splash picture (.bmp 24/32 bit; empty = Dimobox logo; logo.bmp in the VM folder works too):", L, T + 228, 560));
            state->logoImage = pcAdd(Edit(hwnd, ToWide(c.logoImage), L, T + 248, 470));
            pcAdd(Button(hwnd, L"...", IdBrowseLogo, L + 476, T + 248, 64));

            // ---- Storage ----
            page = 3;
            add(Label(hwnd, L"Controller:", L, T + 3, 100));
            state->sata = pcAdd(Combo(hwnd, L + 104, T, 320));
            FillCombo(state->sata, { L"IDE (PIIX4, all OSes)", L"AHCI SATA (ICH9: Windows 7+, Linux)" }, c.sataMode == "ahci" ? 1 : 0);
            state->legacy = { c.isaOnly, c.scsi, c.scsiImages, c.scsiCd };
            state->legacyButton = pcAdd(Button(hwnd, state->legacy.Caption().c_str(), IdLegacyStorage, L + 438, T, 202));

            add(Label(hwnd, L"Hard disk (.ddi .vhd .img .vmdk .vdi .qcow2 .qed .hdd):", L, T + 36, 500));
            state->hdd = pcAdd(Edit(hwnd, ToWide(c.hdd), L, T + 56, 470));
            pcAdd(Button(hwnd, L"...", IdBrowseHdd, L + 476, T + 56, 64));

            add(Label(hwnd, L"IDE secondary master - CD/DVD (.iso):", L, T + 88, 500));
            state->cdrom = pcAdd(Edit(hwnd, ToWide(c.cdrom), L, T + 108, 400));
            pcAdd(Button(hwnd, L"...", IdBrowseCd, L + 406, T + 108, 64));
            pcAdd(Button(hwnd, L"Eject", IdEjectCd, L + 476, T + 108, 64));
            pcAdd(Button(hwnd, Tx(L"Add-ons CD", L"Дополнения", L"Доповнення"), IdGuestIso, L + 546, T + 108, 94));

            add(Label(hwnd, L"Floppy A: (.img, .ima, .vfd):", L, T + 140, 500));
            state->floppy = pcAdd(Edit(hwnd, ToWide(c.floppy), L, T + 160, 400));
            pcAdd(Button(hwnd, L"...", IdBrowseFloppy, L + 406, T + 160, 64));
            pcAdd(Button(hwnd, L"Eject", IdEjectFloppy, L + 476, T + 160, 64));

            add(Label(hwnd, L"Create a new hard disk (replaces the field above):", L, T + 200, 500));
            add(Label(hwnd, L"Size", L, T + 222, 120));
            state->diskSize = pcAdd(Combo(hwnd, L, T + 242, 120));
            SendMessageW(state->diskSize, CB_ADDSTRING, 0, (LPARAM)Tx(L"No", L"Нет", L"Ні"));

            for (unsigned int mb : DiskSizes)
            {
                SendMessageW(state->diskSize, CB_ADDSTRING, 0, (LPARAM)SizeText(mb).c_str());
            }

            SendMessageW(state->diskSize, CB_SETCURSEL, 0, 0);

            add(Label(hwnd, L"Format", L + 130, T + 222, 130));
            state->diskFormat = pcAdd(Combo(hwnd, L + 130, T + 242, 130));
            FillCombo(state->diskFormat, { L"DDI (fastest)", L"VHD (dynamic)", L"IMG (raw)", L"VDI (VirtualBox)", L"VMDK (VMware)", L"QCOW2 (QEMU)" }, 0);

            add(Label(hwnd, L"Partitions", L + 270, T + 222, 120));
            state->diskScheme = pcAdd(Combo(hwnd, L + 270, T + 242, 120));
            FillCombo(state->diskScheme, { L"None (empty)", L"MBR", L"GPT" }, 1);

            add(Label(hwnd, L"File system", L + 400, T + 222, 140));
            state->diskFs = pcAdd(Combo(hwnd, L + 400, T + 242, 140));
            FillCombo(state->diskFs, { L"FAT32", L"FAT16", L"NTFS (Setup)", L"Unformatted" }, 0);

            add(Label(hwnd, L"Windows 7/8/10/11: MBR or GPT + \"NTFS (Setup)\" - Windows Setup formats the partition.", L, T + 280, 560));
            add(Label(hwnd, L"DDI: own Dimobox format, 1 MB blocks, grows as data is written, up to 2 TB.", L, T + 300, 560));

            add(Label(hwnd, L"Shared folder of this computer (disk D: in the VM; changes are copied back while it runs):", L, T + 330, 560));
            state->shared = pcAdd(Edit(hwnd, ToWide(c.shared), L, T + 350, 400));
            pcAdd(Button(hwnd, L"...", IdBrowseShared, L + 406, T + 350, 64));
            pcAdd(Button(hwnd, L"None", IdClearShared, L + 476, T + 350, 64));

            // ---- BIOS ----
            page = 4;
            add(Label(hwnd, L"BIOS ROM (64/128/256 KB image, like 86Box; empty = built-in Dimobox BIOS):", L, T, 560));
            state->biosRom = pcAdd(Edit(hwnd, ToWide(c.biosRom), L, T + 20, 400));
            pcAdd(Button(hwnd, L"...", IdBrowseBios, L + 406, T + 20, 64));
            pcAdd(Button(hwnd, L"Built-in", IdClearBios, L + 476, T + 20, 100));

            state->secure = pcAdd(Button(hwnd, L"Secure Boot (only enrolled boot loaders start)", 0, L, T + 58, 360, 24, BS_AUTOCHECKBOX));
            SendMessageW(state->secure, BM_SETCHECK, c.secureBoot ? BST_CHECKED : BST_UNCHECKED, 0);

            std::wstring keys = std::wstring(Tx(L"Forget keys (", L"Забыть ключи (", L"Забути ключі (")) + std::to_wstring(c.secureDb.empty() ? 0 : (c.secureDb.size() + 1) / 17) + L")";

            pcAdd(Button(hwnd, keys.c_str(), IdForgetKeys, L + 400, T + 58, 160));

            state->logo = pcAdd(Button(hwnd, L"Boot logo (off: text POST screen)", 0, L, T + 90, 325, 24, BS_AUTOCHECKBOX));
            SendMessageW(state->logo, BM_SETCHECK, c.showLogo ? BST_CHECKED : BST_UNCHECKED, 0);

            add(Label(hwnd, L"Delay:", L + 330, T + 93, 80));
            state->logoDelay = pcAdd(Combo(hwnd, L + 414, T + 90, 90));

            int delay = 1;

            for (int i = 0; i < 5; i++)
            {
                std::wstring text = std::to_wstring(LogoDelays[i] / 1000) + L" s";

                SendMessageW(state->logoDelay, CB_ADDSTRING, 0, (LPARAM)text.c_str());

                delay = LogoDelays[i] == c.logoMs ? i : delay;
            }

            SendMessageW(state->logoDelay, CB_SETCURSEL, delay, 0);

            state->numLock = pcAdd(Button(hwnd, L"Num Lock on at boot", 0, L, T + 122, 300, 24, BS_AUTOCHECKBOX));
            SendMessageW(state->numLock, BM_SETCHECK, c.numLock ? BST_CHECKED : BST_UNCHECKED, 0);

            add(Label(hwnd, L"Real-time clock of the VM (CMOS):", L, T + 162, 400));
            state->hostClock = pcAdd(Button(hwnd, L"Use host time", IdHostClock, L, T + 184, 160, 24, BS_AUTOCHECKBOX));
            SendMessageW(state->hostClock, BM_SETCHECK, c.timeOffset == 0 ? BST_CHECKED : BST_UNCHECKED, 0);

            state->date = add(CreateWindowExW(0, DATETIMEPICK_CLASSW, L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP | DTS_SHORTDATEFORMAT,
                FX(L + 170), FY(T + 184), FS(150), FS(24), hwnd, nullptr, nullptr, nullptr));
            state->time = add(CreateWindowExW(0, DATETIMEPICK_CLASSW, L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP | DTS_TIMEFORMAT,
                FX(L + 330), FY(T + 184), FS(120), FS(24), hwnd, nullptr, nullptr, nullptr));

            SetFont(state->date);
            SetFont(state->time);

            {
                std::time_t t = std::time(nullptr) + (std::time_t)c.timeOffset;
                std::tm local = {};

                localtime_s(&local, &t);

                SYSTEMTIME st{};

                st.wYear = (WORD)(local.tm_year + 1900);
                st.wMonth = (WORD)(local.tm_mon + 1);
                st.wDay = (WORD)local.tm_mday;
                st.wHour = (WORD)local.tm_hour;
                st.wMinute = (WORD)local.tm_min;
                st.wSecond = (WORD)local.tm_sec;

                SendMessageW(state->date, DTM_SETSYSTEMTIME, GDT_VALID, (LPARAM)&st);
                SendMessageW(state->time, DTM_SETSYSTEMTIME, GDT_VALID, (LPARAM)&st);
            }

            add(Label(hwnd, L"The guest can also change its clock (DOS TIME, Windows); the host clock never changes.", L, T + 220, 560));
            add(Label(hwnd, L"Firmware:", L, T + 254, 80));
            state->firmware = pcAdd(Combo(hwnd, L + 84, T + 250, 260, IdFirmware));
            FillCombo(state->firmware, { L"Dimobox PC BIOS (legacy)", L"External BIOS ROM (field above)", L"UEFI (OVMF image, experimental)" },
                c.firmware == "uefi" ? 2 : (c.firmware == "rom" || (c.firmware == "bios" && !c.biosRom.empty() && false) ? 1 : 0));

            add(Label(hwnd, L"UEFI image (OVMF .fd, 32-bit IA32 build):", L, T + 284, 400));
            state->uefiImage = pcAdd(Edit(hwnd, ToWide(c.uefiImage), L, T + 304, 470));
            pcAdd(Button(hwnd, L"...", IdBrowseUefi, L + 476, T + 304, 64));

            ShowPage(state, 0);
            UpdatePcFields(state);

            // ВМ работает: менять можно только дискету и CD (остальное — после выключения)
            if (state->running)
            {
                EnumChildWindows(hwnd, [](HWND child, LPARAM param) -> BOOL
                    {
                        FormState* s = (FormState*)param;
                        int id = GetDlgCtrlID(child);
                        wchar_t cls[32] = {};
                        GetClassNameW(child, cls, 32);

                        bool media = child == s->cdrom || child == s->floppy || child == s->tabs || id == IdBrowseCd ||
                            id == IdBrowseFloppy || id == IdEjectCd || id == IdEjectFloppy || id == IdGuestIso;

                        if (!media && lstrcmpiW(cls, L"Static") != 0)
                        {
                            EnableWindow(child, FALSE);
                        }

                        return TRUE;
                    }, (LPARAM)state);
            }

            Button(hwnd, L"OK", IdFormOk, 480, 454, 100, 30, BS_DEFPUSHBUTTON);
            Button(hwnd, L"Cancel", IdFormCancel, 590, 454, 100, 30);

            UiFormSetup(hwnd);

            return 0;
        }

        case WM_ERASEBKGND:
            return 1;

        case WM_PAINT:
            UiFormPaint(hwnd, state ? state->uiPage : 0, state ? state->uiPill : 0, state ? GetText(state->name) : L"");
            return 0;

        case WM_LBUTTONDOWN:
        {
            int page = state ? UiFormRailHit((short)LOWORD(lParam), (short)HIWORD(lParam)) : -1;

            if (page >= 0 && page != state->uiPage)
            {
                state->uiPage = page;
                SendMessageW(state->tabs, TCM_SETCURSEL, page, 0);
                ShowPage(state, page);
                SetTimer(hwnd, FormPillTimer, 16, nullptr);
            }

            return 0;
        }

        case WM_TIMER:
            if (wParam == FormPillTimer && state)
            {
                float target = (float)state->uiPage;

                state->uiPill += (target - state->uiPill) * 0.28f;

                if (fabs(state->uiPill - target) < 0.01f)
                {
                    state->uiPill = target;
                    KillTimer(hwnd, FormPillTimer);
                }

                RECT rail{ 0, 0, FS(FormRail) + 1, 9999 };

                if (gFormOn == false)
                {
                    rail.right = (LONG)(FormRail * gScale) + 1;
                }

                InvalidateRect(hwnd, &rail, FALSE);
            }
            return 0;

        case WM_DRAWITEM:
            UiFormButton((const DRAWITEMSTRUCT*)lParam);
            return TRUE;

        case WM_CTLCOLORSTATIC:
        case WM_CTLCOLORBTN:
            return UiFormColor((HDC)wParam, false);

        case WM_CTLCOLOREDIT:
        case WM_CTLCOLORLISTBOX:
            return UiFormColor((HDC)wParam, true);

        case WM_NOTIFY:
        {
            NMHDR* header = (NMHDR*)lParam;

            if (state && header->hwndFrom == state->tabs && header->code == TCN_SELCHANGE)
            {
                ShowPage(state, (int)SendMessageW(state->tabs, TCM_GETCURSEL, 0, 0));
            }

            return 0;
        }

        case WM_COMMAND:
        {
            int id = LOWORD(wParam);

            if (!state)
            {
                break;
            }

            auto browse = [&](HWND edit, const wchar_t* filter)
            {
                std::wstring path = GetText(edit);

                if (OpenFileDialog(hwnd, path, filter))
                {
                    SetWindowTextW(edit, path.c_str());
                }
            };

            // Enter: прежде это делала кнопка по умолчанию
            if (id == IDOK)
            {
                id = IdFormOk;
            }

            switch (id)
            {
            case IdLegacyStorage:
                if (!state->running && IsWindowEnabled(state->legacyButton)
                    && LegacyDialog::Show(hwnd, state->legacy))
                {
                    SetWindowTextW(state->legacyButton, state->legacy.Caption().c_str());
                    UpdatePcFields(state);
                }
                return 0;

            case IdGuestIso:
            {
                // образ дополнений лежит рядом с программой; при работающей ВМ диск сменится сразу после OK
                wchar_t exe[MAX_PATH] = {};

                GetModuleFileNameW(nullptr, exe, MAX_PATH);

                fs::path iso = fs::path(exe).parent_path() / L"Dimobox-GuestAdditions.iso";
                std::error_code ec;

                if (fs::exists(iso, ec))
                {
                    SetWindowTextW(state->cdrom, iso.wstring().c_str());
                }
                else
                {
                    MessageBoxW(hwnd, Tx(L"Dimobox-GuestAdditions.iso was not found next to the program.",
                        L"Рядом с программой нет файла Dimobox-GuestAdditions.iso.",
                        L"Поруч із програмою немає файлу Dimobox-GuestAdditions.iso."), L"Dimobox Virtual PC", MB_OK | MB_ICONWARNING);
                }

                return 0;
            }

            case IdMachine:
                if (HIWORD(wParam) == CBN_SELCHANGE)
                {
                    UpdatePcFields(state);
                }
                return 0;

            case IdPreset:
                if (HIWORD(wParam) == CBN_SELCHANGE)
                {
                    ApplyPreset(hwnd, state, (int)SendMessageW(state->preset, CB_GETCURSEL, 0, 0));
                }
                return 0;

            case IdHostClock:
                UpdatePcFields(state);
                return 0;

            case IdBrowseHdd: browse(state->hdd, HddFilter); return 0;
            case IdBrowseCd: browse(state->cdrom, IsoFilter); return 0;
            case IdBrowseFloppy: browse(state->floppy, FloppyFilter); return 0;
            case IdBrowseBios: browse(state->biosRom, RomFilter); return 0;
            case IdClearBios: SetWindowTextW(state->biosRom, L""); return 0;
            case IdBrowseLogo: browse(state->logoImage, BmpFilter); return 0;
            case IdBrowseUefi: browse(state->uefiImage, UefiFilter); return 0;
            case IdEjectCd: SetWindowTextW(state->cdrom, L""); return 0;
            case IdClearShared: SetWindowTextW(state->shared, L""); return 0;
            case IdEnableHv: EnableHypervisor(hwnd, true); return 0;

            case IdBrowseShared:
            {
                // выбор папки (как общая папка VirtualBox)
                BROWSEINFOW info = {};
                wchar_t name[MAX_PATH] = {};

                info.hwndOwner = hwnd;
                info.pszDisplayName = name;
                info.lpszTitle = L"Shared folder";
                info.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;

                if (PIDLIST_ABSOLUTE list = SHBrowseForFolderW(&info))
                {
                    wchar_t path[MAX_PATH] = {};

                    if (SHGetPathFromIDListW(list, path))
                    {
                        SetWindowTextW(state->shared, path);
                    }

                    CoTaskMemFree(list);
                }
                return 0;
            }
            case IdEjectFloppy: SetWindowTextW(state->floppy, L""); return 0;

            case IdForgetKeys:
                state->forgetKeys = true;
                SetWindowTextW((HWND)lParam, L"Keys cleared");
                return 0;

            case IdFormCancel:
                DestroyWindow(hwnd);
                return 0;

            case IdFormOk:
            {
                VmConfig candidate = *state->config;

                auto sel = [](HWND combo) { return (int)SendMessageW(combo, CB_GETCURSEL, 0, 0); };
                auto checked = [](HWND box) { return SendMessageW(box, BM_GETCHECK, 0, 0) == BST_CHECKED; };

                candidate.name = ToUtf8(GetText(state->name));

                if (!state->presetTitle.empty())
                {
                    candidate.icon = state->presetTitle;
                }

                candidate.machine = sel(state->machine) == 1 ? "pc" : "dimobox";
                candidate.audio = checked(state->audio);

                int ram = sel(state->ram);
                int vram = sel(state->vram);

                if (ram >= 0 && ram < (int)VmConfig::RamChoiceCount)
                {
                    candidate.ramMb = VmConfig::RamChoices[ram];
                }

                if (vram >= 0 && vram < (int)VmConfig::VramChoiceCount)
                {
                    candidate.vramMb = VmConfig::VramChoices[vram];
                }

                candidate.vga = sel(state->vga) == 1 ? "cirrus" : sel(state->vga) == 2 ? "virtio" : sel(state->vga) == 3 ? "vmsvga" : sel(state->vga) == 4 ? "vmsvga3d" : sel(state->vga) == 5 ? "dimobox" : "std";
                candidate.voodoo = SendMessageW(state->voodoo, BM_GETCHECK, 0, 0) == BST_CHECKED;

                // порядок загрузки: каждое устройство один раз
                const char* keys[3] = { "floppy", "hdd", "cd" };

                int b0 = sel(state->boot[0]), b1 = sel(state->boot[1]), b2 = sel(state->boot[2]);

                if (b0 < 0 || b1 < 0 || b2 < 0 || b0 == b1 || b1 == b2 || b0 == b2)
                {
                    ShowError(hwnd, "Boot order: choose each device once (System tab).");
                    return 0;
                }

                candidate.boot = keys[b0];
                candidate.bootOrder = std::string(keys[b0]) + "," + keys[b1] + "," + keys[b2];

                // 1280 x 800 (планшет) — седьмой пункт: ширина 1280 и своя высота
                candidate.guiWidth = sel(state->guiRes) == 6 ? 1280 : GuiWidths[std::max(0, std::min(5, sel(state->guiRes)))];
                candidate.guiHeight = sel(state->guiRes) == 6 ? 800 : 0;
                candidate.textMode = ToUtf8(TextModes[std::max(0, sel(state->textMode))]);
                int controller = state->savedController >= 0 ? state->savedController : sel(state->sata);
                candidate.sataMode = controller == 1 ? "ahci" : "ide";

                candidate.hdd = ToUtf8(GetText(state->hdd));
                candidate.cdrom = ToUtf8(GetText(state->cdrom));
                candidate.shared = ToUtf8(GetText(state->shared));
                candidate.floppy = ToUtf8(GetText(state->floppy));
                if (candidate.IsPc() && !state->running)
                {
                    state->legacy.Apply(candidate);
                    if (candidate.scsi && !LegacyDialog::Validate(hwnd, candidate, state->vmFolder))
                        return 0;
                }

                candidate.biosRom = ToUtf8(GetText(state->biosRom));
                candidate.secureBoot = checked(state->secure);
                candidate.showLogo = checked(state->logo);
                candidate.logoMs = LogoDelays[std::max(0, sel(state->logoDelay))];
                candidate.numLock = checked(state->numLock);
                candidate.sse = checked(state->sse);
                candidate.acpi = checked(state->acpi);
                candidate.hpetEnabled=!checked(state->disableHpet); candidate.tscEnabled=!checked(state->disableTsc); candidate.multiThread=checked(state->multiThread);
                candidate.x64 = checked(state->x64);
                candidate.jit = checked(state->jit);
                candidate.hwAccel = checked(state->hwAccel);
                candidate.fastMode = checked(state->fastMode);
                candidate.bootHle = checked(state->bootHle);
                candidate.pae = checked(state->pae);
                candidate.ioapic = checked(state->ioapic);
                candidate.cpuLimit = 25u * (unsigned)(std::max(0, sel(state->cpuLimit)) + 1);
                candidate.cpus = (unsigned)std::max(0, sel(state->cpus)) + 1u;
                candidate.sound = checked(state->sound);
                candidate.hda = checked(state->hda);
                candidate.ac97 = checked(state->ac97);
                candidate.modem = sel(state->netMode)==3 || sel(state->netMode)==4;
                candidate.network = sel(state->netMode)!=0 && sel(state->netMode)!=4;
                candidate.networkMode=!candidate.network?"none":sel(state->netMode)==2?"tap":"user";
                candidate.dnsServer=ToUtf8(GetText(state->dns)); candidate.hostForward=ToUtf8(GetText(state->forward)); candidate.forwardBind=ToUtf8(GetText(state->forwardBind));
                int tapIndex=sel(state->tap)-1;
                candidate.tapAdapter=tapIndex>=0 && tapIndex<(int)state->tapAdapters.size()?state->tapAdapters[tapIndex].id:"";
                candidate.nic2 = sel(state->nic2) == 1 ? "rtl8139" : (sel(state->nic2) == 2 ? "e1000" : "");
                candidate.nic=sel(state->netNic)==1?"ne2000":sel(state->netNic)==2?"e1000":"rtl8139";
                candidate.uefiImage = ToUtf8(GetText(state->uefiImage));

                int fw = sel(state->firmware);

                candidate.firmware = fw == 2 ? "uefi" : (fw == 1 ? "rom" : "bios");

                if (candidate.firmware == "rom" && candidate.biosRom.empty())
                {
                    ShowError(hwnd, "Firmware: choose the BIOS ROM file (BIOS tab) or select Dimobox PC BIOS.");
                    return 0;
                }

                if (candidate.firmware == "uefi" && candidate.uefiImage.empty())
                {
                    ShowError(hwnd, "Firmware: choose the UEFI image (OVMF .fd) or select Dimobox PC BIOS.");
                    return 0;
                }
                candidate.logoImage = ToUtf8(GetText(state->logoImage));

                if (state->forgetKeys)
                {
                    candidate.secureDb.clear();
                }

                if (checked(state->hostClock))
                {
                    candidate.timeOffset = 0;
                }
                else
                {
                    SYSTEMTIME d{}, t{};

                    SendMessageW(state->date, DTM_GETSYSTEMTIME, 0, (LPARAM)&d);
                    SendMessageW(state->time, DTM_GETSYSTEMTIME, 0, (LPARAM)&t);

                    std::tm local = {};

                    local.tm_year = d.wYear - 1900;
                    local.tm_mon = d.wMonth - 1;
                    local.tm_mday = d.wDay;
                    local.tm_hour = t.wHour;
                    local.tm_min = t.wMinute;
                    local.tm_sec = t.wSecond;
                    local.tm_isdst = -1;

                    std::time_t chosen = std::mktime(&local);

                    if (chosen != (std::time_t)-1)
                    {
                        candidate.timeOffset = (long long)(chosen - std::time(nullptr));
                    }
                }

                NewDiskSpec disk;

                int size = sel(state->diskSize);

                disk.mb = candidate.IsPc() && size > 0 ? DiskSizes[size - 1] : 0;
                disk.format = std::max(0, sel(state->diskFormat));
                disk.scheme = std::max(0, sel(state->diskScheme));
                disk.fs = std::max(0, sel(state->diskFs));

                std::string diskProblem = CheckDisk(disk);

                if (!diskProblem.empty())
                {
                    ShowError(hwnd, diskProblem);
                    return 0;
                }

                if (disk.mb > 0 && !candidate.hdd.empty() &&
                    MessageBoxW(hwnd, L"A new disk replaces the attached hard disk in this VM (the old file is kept). Continue?",
                        L"DimoboxManager", MB_YESNO | MB_ICONQUESTION) != IDYES)
                {
                    return 0;
                }

                std::string problem = candidate.Validate();

                if (!problem.empty())
                {
                    ShowError(hwnd, problem);
                    return 0;
                }

                state->newDisk = disk;
                *state->config = candidate;
                state->accepted = true;

                DestroyWindow(hwnd);
                return 0;
            }

            default:
                break;
            }

            break;
        }

        case WM_CLOSE:
            DestroyWindow(hwnd);
            return 0;
        }

        return DefWindowProcW(hwnd, message, wParam, lParam);
    }


    bool EditVmForm(HWND owner, const wchar_t* title, VmConfig& config, bool running, NewDiskSpec& newDisk,
        const fs::path& vmFolder = {})
    {
        FormState state;

        state.config = &config;
        state.vmFolder = vmFolder;
        state.running = running;

        RECT outer{ 0, 0, (LONG)(FormClientW * gScale), (LONG)(FormClientH * gScale) };

        AdjustWindowRectEx(&outer, WS_POPUP | WS_CAPTION | WS_SYSMENU, FALSE, WS_EX_DLGMODALFRAME | WS_EX_CONTROLPARENT);

        int w = outer.right - outer.left;
        int h = outer.bottom - outer.top;
        int x, y;

        CenterOn(owner, x, y, w, h);

        gFormOn = true;

        HWND form = CreateWindowExW(WS_EX_DLGMODALFRAME | WS_EX_CONTROLPARENT, FormClass, Lang::TrW(title),
            WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_CLIPCHILDREN, x, y, w, h,
            owner, nullptr, GetModuleHandleW(nullptr), &state);

        gFormOn = false;

        if (!form)
        {
            return false;
        }

        RunModal(owner, form);

        newDisk = state.newDisk;

        return state.accepted;
    }


    // свободное имя нового диска в папке ВМ
    fs::path NewDiskPath(const fs::path& folder, int format)
    {
        const wchar_t* ext = DiskExtensions[std::clamp(format, 0, 5)];

        std::error_code ec;

        for (int i = 1; i < 100; i++)
        {
            fs::path p = folder / ((i == 1 ? std::wstring(L"disk") : L"disk" + std::to_wstring(i)) + ext);

            if (!fs::exists(p, ec))
            {
                return p;
            }
        }

        return folder / (std::wstring(L"disk_new") + ext);
    }


    // эмулятор с аргументами: ждёт окончания, код возврата
    bool RunEmulatorCode(const std::wstring& arguments, DWORD& code)
    {
        fs::path emulator = gExeDir / EmulatorName;

        std::wstring command = L"\"" + emulator.wstring() + L"\" " + arguments;

        STARTUPINFOW startup{};

        startup.cb = sizeof(startup);

        PROCESS_INFORMATION process{};

        std::wstring workDir = gExeDir.wstring();

        if (!CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
            nullptr, workDir.c_str(), &startup, &process))
        {
            return false;
        }

        WaitForSingleObject(process.hProcess, INFINITE);

        GetExitCodeProcess(process.hProcess, &code);

        CloseHandle(process.hThread);
        CloseHandle(process.hProcess);

        return true;
    }


    // создаёт образ; с разметкой — через DimoboxCore.exe --make-disk (MBR/GPT + FAT)
    bool MakeDisk(const fs::path& path, const NewDiskSpec& d)
    {
        if (d.scheme == 0)
        {
            return CreateDiskImage(ToUtf8(path.wstring()), d.mb);
        }

        const wchar_t* fsNames[4] = { L"fat32", L"fat16", L"ntfs", L"none" };

        std::wstring args = L"--make-disk \"" + path.wstring() + L"\" " + std::to_wstring(d.mb) + L" " +
            (d.scheme == 2 ? L"gpt" : L"mbr") + L" " + fsNames[std::clamp(d.fs, 0, 3)];

        HCURSOR old = SetCursor(LoadCursorW(nullptr, IDC_WAIT));

        DWORD code = 1;

        bool ok = RunEmulatorCode(args, code) && code == 0;

        SetCursor(old);

        return ok;
    }



    // ============================================================
    // Форма «создать образ диска»
    // ============================================================

    struct DiskFormState
    {
        bool accepted = false;
        std::wstring path;
        NewDiskSpec spec;
        HWND pathEdit = nullptr;
        HWND size = nullptr;
        HWND scheme = nullptr;
        HWND fs = nullptr;
    };


    LRESULT CALLBACK DiskFormProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam)
    {
        DiskFormState* state = (DiskFormState*)GetWindowLongPtrW(hwnd, GWLP_USERDATA);

        switch (message)
        {
        case WM_CREATE:
        {
            state = (DiskFormState*)((CREATESTRUCTW*)lParam)->lpCreateParams;

            SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)state);

            Label(hwnd, L"File (.ddi - Dimobox fast disk, .vhd - dynamic VHD, .img - raw):", 16, 14, 470);
            state->pathEdit = Edit(hwnd, state->path, 16, 34, 400);
            Button(hwnd, L"...", IdDiskBrowse, 422, 34, 64);

            Label(hwnd, L"Size:", 16, 72, 140);
            state->size = Combo(hwnd, 16, 92, 140);

            for (unsigned int mb : DiskSizes)
            {
                SendMessageW(state->size, CB_ADDSTRING, 0, (LPARAM)SizeText(mb).c_str());
            }

            SendMessageW(state->size, CB_SETCURSEL, 6, 0);

            Label(hwnd, L"Partitions:", 170, 72, 140);
            state->scheme = Combo(hwnd, 170, 92, 140);
            FillCombo(state->scheme, { L"None (empty)", L"MBR", L"GPT" }, 1);

            Label(hwnd, L"File system:", 324, 72, 160);
            state->fs = Combo(hwnd, 324, 92, 160);
            FillCombo(state->fs, { L"FAT32", L"FAT16", L"NTFS (Setup)", L"Unformatted" }, 0);

            Label(hwnd, L"For Windows 7/8/10/11 choose MBR or GPT and NTFS (Setup).", 16, 132, 470);

            Button(hwnd, L"Create", IdFormOk, 300, 168, 90, 28, BS_DEFPUSHBUTTON);
            Button(hwnd, L"Cancel", IdFormCancel, 396, 168, 90, 28);

            return 0;
        }

        case WM_COMMAND:
            if (!state)
            {
                break;
            }

            switch (LOWORD(wParam))
            {
            case IdDiskBrowse:
            {
                std::wstring path = GetText(state->pathEdit);

                if (SaveFileDialog(hwnd, path, NewDiskFilter, L"ddi"))
                {
                    SetWindowTextW(state->pathEdit, path.c_str());
                }

                return 0;
            }

            case IdFormOk:
            {
                state->path = GetText(state->pathEdit);

                int index = (int)SendMessageW(state->size, CB_GETCURSEL, 0, 0);

                state->spec.mb = index >= 0 ? DiskSizes[index] : 0;
                state->spec.scheme = (int)SendMessageW(state->scheme, CB_GETCURSEL, 0, 0);
                state->spec.fs = (int)SendMessageW(state->fs, CB_GETCURSEL, 0, 0);

                std::string ascii = ToUtf8(state->path);

                state->spec.format = HasExtension(ascii, ".vhd") ? 1 : (HasExtension(ascii, ".ddi") ? 0 : 2);

                if (state->path.empty() || state->spec.mb == 0)
                {
                    ShowError(hwnd, "Choose a file and a size.");
                    return 0;
                }

                std::string problem = CheckDisk(state->spec);

                if (!problem.empty())
                {
                    ShowError(hwnd, problem);
                    return 0;
                }

                state->accepted = true;

                DestroyWindow(hwnd);
                return 0;
            }

            case IdFormCancel:
                DestroyWindow(hwnd);
                return 0;
            }

            break;

        case WM_CLOSE:
            DestroyWindow(hwnd);
            return 0;
        }

        return DefWindowProcW(hwnd, message, wParam, lParam);
    }



    // ============================================================
    // Действия
    // ============================================================

    void NewVm(HWND owner)
    {
        VmConfig config;

        config.name = "New VM";
        config.machine = "pc";
        config.ramMb = 64;

        NewDiskSpec newDisk;

        if (!EditVmForm(owner, L"New virtual machine", config, false, newDisk))
        {
            return;
        }

        fs::path folder = VmsDir() / ToWide(config.name);

        std::error_code ec;

        if (fs::exists(folder, ec))
        {
            ShowError(owner, "A virtual machine with this name already exists.");
            return;
        }

        if (!CreateVmFolder(ToUtf8(folder.wstring()), config))
        {
            ShowError(owner, "Cannot create the virtual machine folder.");
            return;
        }

        if (newDisk.mb > 0)
        {
            fs::path disk = NewDiskPath(folder, newDisk.format);

            if (!MakeDisk(disk, newDisk))
            {
                ShowError(owner, "Cannot create the hard disk image.");
            }
            else
            {
                config.hdd = ToUtf8(disk.filename().wstring());

                config.Save(ToUtf8((folder / VmConfigName).wstring()));
            }
        }

        ScanVms();
        RefreshList();
    }


    void SettingsVm(HWND owner)
    {
        int index = SelectedVm();

        if (index < 0)
        {
            return;
        }

        VmConfig config = gVms[index].config;
        Running* running = FindRunning(gVms[index].folder);

        NewDiskSpec newDisk;

        if (!EditVmForm(owner, L"Virtual machine settings", config, running != nullptr, newDisk, ToWide(gVms[index].folder)))
        {
            return;
        }

        fs::path folder = ToWide(gVms[index].folder);

        if (newDisk.mb > 0)
        {
            fs::path disk = NewDiskPath(folder, newDisk.format);

            if (!MakeDisk(disk, newDisk))
            {
                ShowError(owner, "Cannot create the hard disk image.");
                return;
            }

            config.hdd = ToUtf8(disk.filename().wstring());
        }

        if (!config.Save(ToUtf8((folder / VmConfigName).wstring())))
        {
            ShowError(owner, "Cannot save the settings.");
            return;
        }

        gVms[index].config = config;

        // запущенная ВМ перечитает дискету и CD
        running = FindRunning(gVms[index].folder);

        if (running)
        {
            SendVmCommand(*running, L"Media");
        }

        RefreshList();
    }


    void StartVm(HWND owner)
    {
        int index = SelectedVm();

        if (index < 0)
        {
            return;
        }

        if (FindRunning(gVms[index].folder))
        {
            ShowInfo(owner, L"This virtual machine is already running.");
            return;
        }

        fs::path emulator = gExeDir / EmulatorName;

        std::error_code ec;

        if (!fs::exists(emulator, ec))
        {
            ShowError(owner, "DimoboxCore.exe was not found next to DimoboxManager.exe.");
            return;
        }

        fs::path folder = fs::absolute(ToWide(gVms[index].folder), ec);

        // ускорение включено в машине, но не в Windows: предложить включить (или больше не спрашивать)
        if (gVms[index].config.IsPc() && gVms[index].config.hwAccel && !gVms[index].config.fastMode && HvAskAllowed() && !HypervisorReady())
        {
            int answer = MessageBoxW(owner,
                L"This machine can run many times faster with hardware virtualization (as in VMware), but the Windows component \"Windows Hypervisor Platform\" is off.\n\n"
                L"Yes - turn it on now (administrator rights and a restart are needed; the machine starts now without it).\n"
                L"No - start without it this time.\n"
                L"Cancel - start without it and do not ask again.",
                L"Hardware virtualization", MB_YESNOCANCEL | MB_ICONQUESTION);

            if (answer == IDYES)
            {
                EnableHypervisor(owner, true);
            }
            else if (answer == IDCANCEL)
            {
                SetHvAsk(false);
            }
        }

        std::wstring command = L"\"" + emulator.wstring() + L"\" --vm \"" + folder.wstring() + L"\"";

        STARTUPINFOW startup{};

        startup.cb = sizeof(startup);

        PROCESS_INFORMATION process{};

        std::wstring workDir = gExeDir.wstring();

        // без чёрного окна консоли: у машины своё окно
        if (!CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr,
            workDir.c_str(), &startup, &process))
        {
            ShowError(owner, "Cannot start the virtual machine.");
            return;
        }

        CloseHandle(process.hThread);

        Running r;

        r.folder = ToWide(gVms[index].folder);
        r.process = process.hProcess;
        r.pid = process.dwProcessId;

        gRunning.push_back(r);

        RefreshStates();
    }


    // команда выбранной запущенной ВМ
    void ControlVm(HWND owner, const wchar_t* command)
    {
        int index = SelectedVm();

        if (index < 0)
        {
            return;
        }

        Running* r = FindRunning(gVms[index].folder);

        if (!r)
        {
            ShowInfo(owner, L"This virtual machine is not running.");
            return;
        }

        if (!SendVmCommand(*r, command))
        {
            // эмулятор без канала управления (старый или завис)
            if (std::wstring(command) == L"PowerOff" &&
                MessageBoxW(owner, L"The virtual machine does not answer. Stop it forcibly? Unsaved data in it may be lost.",
                    L"DimoboxManager", MB_YESNO | MB_ICONWARNING) == IDYES)
            {
                TerminateProcess(r->process, 1);
            }

            return;
        }

        if (std::wstring(command) == L"Pause")
        {
            r->paused = !r->paused;
        }

        RefreshStates();
    }


    bool CopyFolder(const fs::path& from, const fs::path& to)
    {
        std::error_code ec;

        fs::copy(from, to, fs::copy_options::recursive, ec);

        return !ec;
    }


    void CloneVm(HWND owner)
    {
        int index = SelectedVm();

        if (index < 0)
        {
            return;
        }

        if (FindRunning(gVms[index].folder))
        {
            ShowInfo(owner, L"Power off the virtual machine before cloning it.");
            return;
        }

        VmConfig config = gVms[index].config;

        std::error_code ec;

        std::string baseName = config.name + " (copy)";
        std::string name = baseName;

        for (int i = 2; fs::exists(VmsDir() / ToWide(name), ec) && i < 100; i++)
        {
            name = baseName + " " + std::to_string(i);
        }

        fs::path target = VmsDir() / ToWide(name);

        if (!CopyFolder(ToWide(gVms[index].folder), target))
        {
            ShowError(owner, "Cannot copy the virtual machine folder.");
            return;
        }

        config.name = name;

        config.Save(ToUtf8((target / VmConfigName).wstring()));

        ScanVms();
        RefreshList();
    }


    void DeleteVm(HWND owner)
    {
        int index = SelectedVm();

        if (index < 0)
        {
            return;
        }

        if (FindRunning(gVms[index].folder))
        {
            ShowInfo(owner, L"Power off the virtual machine before deleting it.");
            return;
        }

        std::wstring question = L"Delete \"" + ToWide(gVms[index].config.name) +
            L"\" with all its disks? This cannot be undone.";

        if (MessageBoxW(owner, question.c_str(), L"DimoboxManager", MB_YESNO | MB_ICONWARNING) != IDYES)
        {
            return;
        }

        std::error_code ec;

        fs::remove_all(ToWide(gVms[index].folder), ec);

        if (ec)
        {
            ShowError(owner, "Cannot delete the folder: " + ec.message());
            return;
        }

        ScanVms();
        RefreshList();
    }


    void OpenFolder()
    {
        int index = SelectedVm();

        fs::path folder = index >= 0 ? fs::path(ToWide(gVms[index].folder)) : VmsDir();

        ShellExecuteW(nullptr, L"open", folder.wstring().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }


    void CreateDiskTool(HWND owner)
    {
        DiskFormState state;

        int index = SelectedVm();

        state.path = ((index >= 0 ? fs::path(ToWide(gVms[index].folder)) : VmsDir()) / L"disk.ddi").wstring();

        int w = 470;
        int h = 220;
        int x, y;

        CenterOn(owner, x, y, w, h);

        HWND form = CreateWindowExW(WS_EX_DLGMODALFRAME, DiskFormClass, L"Create a disk image",
            WS_POPUP | WS_CAPTION | WS_SYSMENU, x, y, w, h, owner, nullptr, GetModuleHandleW(nullptr), &state);

        if (!form)
        {
            return;
        }

        RunModal(owner, form);

        if (!state.accepted)
        {
            return;
        }

        std::error_code ec;

        if (fs::exists(state.path, ec) &&
            MessageBoxW(owner, L"The file exists. Replace it?", L"DimoboxManager", MB_YESNO | MB_ICONWARNING) != IDYES)
        {
            return;
        }

        if (!MakeDisk(state.path, state.spec))
        {
            ShowError(owner, "Cannot create the disk image.");
            return;
        }

        ShowInfo(owner, L"Disk image created:\n" + state.path +
            L"\n\nAttach it in Settings -> Hard disk C:.");
    }


    // запускает DimoboxCore.exe с аргументами; wait — дождаться окончания
    bool RunEmulator(const std::wstring& arguments, bool wait, bool console)
    {
        fs::path emulator = gExeDir / EmulatorName;

        std::wstring command = console
            ? L"cmd.exe /k \"" + arguments + L"\""
            : L"\"" + emulator.wstring() + L"\" " + arguments;

        STARTUPINFOW startup{};

        startup.cb = sizeof(startup);

        PROCESS_INFORMATION process{};

        std::wstring workDir = gExeDir.wstring();

        if (!CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE,
            console ? CREATE_NEW_CONSOLE : CREATE_NO_WINDOW, nullptr, workDir.c_str(), &startup, &process))
        {
            return false;
        }

        if (wait)
        {
            WaitForSingleObject(process.hProcess, 30000);
        }

        CloseHandle(process.hThread);
        CloseHandle(process.hProcess);

        return true;
    }


    void DemoFloppyTool(HWND owner)
    {
        std::wstring path = (VmsDir() / L"pcdemo.img").wstring();

        if (!SaveFileDialog(owner, path, L"Floppy image (*.img)\0*.img\0", L"img"))
        {
            return;
        }

        if (!RunEmulator(L"--make-pc-demo \"" + path + L"\"", true, false))
        {
            ShowError(owner, "Cannot run DimoboxCore.exe.");
            return;
        }

        ShowInfo(owner, L"Demo floppy created:\n" + path + L"\n\nAttach it in Settings -> Floppy A:.");
    }


    void DemoIsoTool(HWND owner)
    {
        std::wstring path = (VmsDir() / L"pcdemo.iso").wstring();

        if (!SaveFileDialog(owner, path, L"CD image (*.iso)\0*.iso\0", L"iso"))
        {
            return;
        }

        if (!RunEmulator(L"--make-pc-demo-iso \"" + path + L"\"", true, false))
        {
            ShowError(owner, "Cannot run DimoboxCore.exe.");
            return;
        }

        ShowInfo(owner, L"Demo CD created:\n" + path + L"\n\nAttach it in Settings -> CD/DVD and set Boot first from: CD/DVD.");
    }


    // консоль с прогоном всех наборов тестов эмулятора: число [PASS] и строки [FAIL]
    void SelfTestTool(HWND owner)
    {
        wchar_t temp[MAX_PATH] = {};

        GetTempPathW(MAX_PATH, temp);

        fs::path script = fs::path(temp) / L"dimobox_selftest.bat";

        std::string text = "@echo off\r\ncd /d \"%TEMP%\"\r\nchcp 65001 >nul\r\n";

        const char* suites[] = { "fs", "shell", "exe", "cpu", "asm", "x86", "bios", "pc" };

        for (const char* s : suites)
        {
            std::string log = "%TEMP%\\dimobox_test_" + std::string(s) + ".txt";

            text += "\"" + ToUtf8((gExeDir / EmulatorName).wstring()) + "\" --test-" + std::string(s) + " > \"" + log + "\" 2>&1\r\n";
            text += "for /f %%n in ('find /c \"[PASS]\" ^< \"" + log + "\"') do set PASS=%%n\r\n";
            text += "for /f %%n in ('find /c \"[FAIL]\" ^< \"" + log + "\"') do set FAIL=%%n\r\n";
            text += "echo " + std::string(s) + ": passed %PASS%, failed %FAIL%\r\n";
            text += "find \"[FAIL]\" < \"" + log + "\"\r\n";
        }

        text += "echo.\r\necho Done. \"failed 0\" in every line means all tests passed.\r\n";

        FILE* f = nullptr;

        if (_wfopen_s(&f, script.wstring().c_str(), L"wb") != 0 || !f)
        {
            ShowError(owner, "Cannot write the test script.");
            return;
        }

        fwrite(text.data(), 1, text.size(), f);
        fclose(f);

        std::wstring command = L"cmd.exe /k \"" + script.wstring() + L"\"";

        STARTUPINFOW startup{};

        startup.cb = sizeof(startup);

        PROCESS_INFORMATION process{};

        if (!CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, CREATE_NEW_CONSOLE,
            nullptr, gExeDir.wstring().c_str(), &startup, &process))
        {
            ShowError(owner, "Cannot open the console.");
            return;
        }

        CloseHandle(process.hThread);
        CloseHandle(process.hProcess);
    }


    // GUIDE.md рядом с программой или в папках выше (папка проекта)
    void OpenGuide(HWND owner)
    {
        fs::path dir = gExeDir;
        std::error_code ec;

        for (int i = 0; i < 5; i++)
        {
            fs::path guide = dir / L"GUIDE.md";

            if (fs::exists(guide, ec))
            {
                // .md может быть без программы для открытия: тогда Блокнот
                if ((INT_PTR)ShellExecuteW(owner, L"open", guide.wstring().c_str(), nullptr, nullptr, SW_SHOWNORMAL) <= 32)
                {
                    ShellExecuteW(owner, L"open", L"notepad.exe", (L"\"" + guide.wstring() + L"\"").c_str(), nullptr, SW_SHOWNORMAL);
                }

                return;
            }

            if (!dir.has_parent_path() || dir.parent_path() == dir)
            {
                break;
            }

            dir = dir.parent_path();
        }

        ShowError(owner, "GUIDE.md was not found next to DimoboxManager.exe.");
    }


    void ShowShortcuts(HWND owner)
    {
        ShowInfo(owner,
            L"In the virtual machine window (PC):\n\n"
            L"Click inside the window\tcapture the mouse\n"
            L"Ctrl + Alt\t\trelease the mouse\n"
            L"Ctrl + Alt + F\t\tfull screen on / off\n"
            L"Ctrl + Alt + R\t\treset the machine\n"
            L"Ctrl + Alt + P\t\tpause / resume\n"
            L"Ctrl + Alt + S\t\tscreenshot (BMP in the VM folder)\n"
            L"Ctrl + Alt + End\tsend Ctrl + Alt + Del to the guest\n\n"
            L"PC machines at start (logo screen):\n"
            L"Del\t\t\tBIOS Setup (boot order)\n"
            L"F1\t\t\tDimobox Core shell (files on all disks)\n"
            L"Enter\t\t\tboot now\n\n"
            L"DimoboxOS machines: press Del during start to open BIOS SETUP.");
    }


    void ShowAbout(HWND owner)
    {
        ShowInfo(owner,
            L"DimoboxManager\n\n"
            L"Virtual machines for DimoboxCore:\n"
            L"- DimoboxOS: own CPU, BIOS, file system and shell\n"
            L"- PC (x86): 486/Pentium-class CPU with FPU, VGA, IDE disks (IMG, VHD),\n"
            L"  ATAPI CD-ROM (ISO, El Torito boot), PS/2 keyboard and mouse, PC speaker");
    }



    // ============================================================
    // Главное окно
    // ============================================================

#include "DimoboxStore.inl"

    HMENU BuildMenu()
    {
        HMENU bar = CreateMenu();

        HMENU file = CreatePopupMenu();
        AppendMenuW(file, MF_STRING, IdNew, L"&New virtual machine...\tCtrl+N");
        AppendMenuW(file, MF_STRING, IdStore, L"OS &store (ready machines)...");
        AppendMenuW(file, MF_STRING, IdCoreApps, L"Core applications (download)...");
        AppendMenuW(file, MF_STRING, IdClone, L"&Clone");
        AppendMenuW(file, MF_STRING, IdDelete, L"&Delete");
        AppendMenuW(file, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(file, MF_STRING, IdRefresh, L"&Refresh\tF5");
        AppendMenuW(file, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(file, MF_STRING, IdExit, L"E&xit");

        HMENU machine = CreatePopupMenu();
        AppendMenuW(machine, MF_STRING, IdStart, L"&Start\tEnter");
        AppendMenuW(machine, MF_STRING, IdPause, L"&Pause / resume");
        AppendMenuW(machine, MF_STRING, IdReset, L"&Reset");
        AppendMenuW(machine, MF_STRING, IdShutdown, L"ACPI s&hutdown (power button)");
        AppendMenuW(machine, MF_STRING, IdPowerOff, L"Power &off");
        AppendMenuW(machine, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(machine, MF_STRING, IdSettings, L"S&ettings (disks, CD, memory)...");
        AppendMenuW(machine, MF_STRING, IdOpenFolder, L"Open VM &folder");

        HMENU tools = CreatePopupMenu();
        AppendMenuW(tools, MF_STRING, IdCreateDisk, L"Create &disk image (DDI / VHD / IMG, MBR / GPT)...");
        AppendMenuW(tools, MF_STRING, IdSelfTest, L"Run emulator &self-tests");

        HMENU help = CreatePopupMenu();
        AppendMenuW(help, MF_STRING, IdGuide, L"User &guide (installing an OS, Dimobox Core)\tF1");
        AppendMenuW(help, MF_STRING, IdShortcuts, L"&Keyboard shortcuts");
        AppendMenuW(help, MF_STRING, IdAbout, L"&About");

        // языки: название каждого — на нём самом
        HMENU language = CreatePopupMenu();

        for (int i = 0; i < Lang::Count; i++)
        {
            ::AppendMenuW(language, MF_STRING | (i == Lang::Current() ? MF_CHECKED : 0), (UINT_PTR)(IdLanguageBase + i), Lang::Name(i));
        }

        AppendMenuW(bar, MF_POPUP, (UINT_PTR)file, L"&File");
        AppendMenuW(bar, MF_POPUP, (UINT_PTR)machine, L"&Machine");
        AppendMenuW(bar, MF_POPUP, (UINT_PTR)tools, L"&Tools");
        AppendMenuW(bar, MF_POPUP, (UINT_PTR)language, L"&Language");
        AppendMenuW(bar, MF_POPUP, (UINT_PTR)help, L"&Help");

        return bar;
    }


    void LayoutToolbar(HWND hwnd, int width)
    {
        HDC dc = GetDC(hwnd);
        HGDIOBJ oldFont = dc && gFont ? SelectObject(dc, gFont) : nullptr;
        TEXTMETRICW tm{};

        if (dc && gFont)
        {
            GetTextMetricsW(dc, &tm);
        }

        int buttonHeight = std::max(ToolHeight, 40 + (int)tm.tmHeight + 8);
        int x = 10;
        int row = 0;

        for (const ToolButtonInfo& info : ToolButtons)
        {
            HWND button = GetDlgItem(hwnd, info.id);
            if (!button) continue;

            wchar_t text[128] = {};
            GetWindowTextW(button, text, (int)_countof(text));

            SIZE extent{};
            if (dc) GetTextExtentPoint32W(dc, text, lstrlenW(text), &extent);

            int buttonWidth = std::max(ToolWidth, (int)extent.cx + 16);
            int gap = (info.id == IdStart || info.id == IdClone) ? 14 : 4;

            if (x > 10 && x + gap + buttonWidth > width - 10)
            {
                ++row;
                x = 10;
                gap = 0;
            }

            x += gap;
            MoveWindow(button, x, 8 + row * (buttonHeight + 4), buttonWidth, buttonHeight, TRUE);
            x += buttonWidth;
        }

        ToolbarBand = 8 + (row + 1) * buttonHeight + 8;

        if (dc)
        {
            if (oldFont) SelectObject(dc, oldFont);
            ReleaseDC(hwnd, dc);
        }
    }


    void Layout(int width, int height)
    {
        int h = std::max(100, height - ToolbarBand - 16);

        if (gList) MoveWindow(gList, 8, ToolbarBand + 8, ListWidth, h, TRUE);
        if (gDetails) MoveWindow(gDetails, ListWidth + 16, ToolbarBand + 8, std::max(100, width - ListWidth - 24), h, TRUE);
    }


    void UpdateToolbarLanguage(HWND hwnd)
    {
        for (const ToolButtonInfo& info : ToolButtons)
        {
            HWND button = GetDlgItem(hwnd, info.id);
            if (button) SetWindowTextW(button, Lang::TrW(info.text));
        }

        InvalidateRect(hwnd, nullptr, TRUE);
    }


    void Command(HWND hwnd, int id)
    {
        // смена языка: меню заново, окна перерисовываются (BIOS и Dimobox Core — при следующем запуске машины)
        if (id >= IdLanguageBase && id < IdLanguageBase + Lang::Count)
        {
            Lang::Set(id - IdLanguageBase);

            // строки меню берутся заново при открытии кнопки «Меню»
            UpdateToolbarLanguage(hwnd);
            RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_ERASE);
            return;
        }

        switch (id)
        {
        case IdNew: NewVm(hwnd); break;
        case IdStore: StoreWindow(hwnd); break;
        case IdCoreApps:
            ShellExecuteW(hwnd, L"open", L"https://github.com/Dimobox-official/Dimobox-Core-App-Store/releases", nullptr, nullptr, SW_SHOWNORMAL);
            break;
        case IdSettings: SettingsVm(hwnd); break;
        case IdStart: StartVm(hwnd); break;
        case IdPause: ControlVm(hwnd, L"Pause"); break;
        case IdReset: ControlVm(hwnd, L"Reset"); break;
        case IdPowerOff: ControlVm(hwnd, L"PowerOff"); break;
        case IdShutdown: ControlVm(hwnd, L"Shutdown"); break;
        case IdClone: CloneVm(hwnd); break;
        case IdDelete: DeleteVm(hwnd); break;
        case IdRefresh: ScanVms(); RefreshList(); break;
        case IdOpenFolder: OpenFolder(); break;
        case IdCreateDisk: CreateDiskTool(hwnd); break;
        case IdDemoFloppy: DemoFloppyTool(hwnd); break;
        case IdDemoIso: DemoIsoTool(hwnd); break;
        case IdSelfTest: SelfTestTool(hwnd); break;
        case IdShortcuts: ShowShortcuts(hwnd); break;
        case IdGuide: OpenGuide(hwnd); break;
        case IdAbout: ShowAbout(hwnd); break;
        case IdExit: DestroyWindow(hwnd); break;
        default: break;
        }
    }


#include "DimoboxOsIcons.inl"
#include "DimoboxUi.inl"

    LRESULT CALLBACK MainProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam)
    {
        switch (message)
        {
        case WM_CREATE:
        {
            gMain = hwnd;

            for (const ToolButtonInfo& b : ToolButtons)
            {
                // прежние кнопки скрыты: хранят «доступна / нет» (UpdateToolbar)
                ShowWindow(Button(hwnd, b.text, b.id, 10, 8, ToolWidth, ToolHeight, BS_OWNERDRAW), SW_HIDE);
            }

            gList = CreateWindowExW(WS_EX_CLIENTEDGE, L"LISTBOX", L"",
                WS_CHILD | WS_TABSTOP | WS_VSCROLL | LBS_OWNERDRAWFIXED | LBS_HASSTRINGS |
                LBS_NOTIFY | LBS_NOINTEGRALHEIGHT | LBS_WANTKEYBOARDINPUT,
                8, ToolbarBand + 8, ListWidth, 300, hwnd, (HMENU)(INT_PTR)IdVmList, nullptr, nullptr);

            SetFont(gList);

            gDetails = CreateWindowExW(WS_EX_CLIENTEDGE, DetailsClass, L"",
                WS_CHILD, ListWidth + 16, ToolbarBand + 8, 600, 300, hwnd, nullptr, nullptr, nullptr);

            ScanVms();
            RefreshList();
            UiInit(hwnd);

            SetTimer(hwnd, StateTimer, 1000, nullptr);

            return 0;
        }

        case WM_MEASUREITEM:
        {
            MEASUREITEMSTRUCT* m = (MEASUREITEMSTRUCT*)lParam;

            if (m->CtlType == ODT_LISTBOX)
            {
                m->itemHeight = 62;
                return TRUE;
            }

            break;
        }

        case WM_DRAWITEM:
        {
            const DRAWITEMSTRUCT* d = (const DRAWITEMSTRUCT*)lParam;

            if (d->CtlType == ODT_BUTTON)
            {
                DrawToolButton(d);
                return TRUE;
            }

            if (d->CtlType == ODT_LISTBOX)
            {
                DrawVmItem(d);
                return TRUE;
            }

            break;
        }

        case WM_VKEYTOITEM:
            if ((HWND)lParam == gList)
            {
                switch (LOWORD(wParam))
                {
                case VK_RETURN: StartVm(hwnd); return -2;
                case VK_DELETE: DeleteVm(hwnd); return -2;
                case VK_F5: ScanVms(); RefreshList(); return -2;
                default: return -1;
                }
            }

            break;

        case WM_PAINT:
            UiPaint(hwnd);
            return 0;

        case WM_ERASEBKGND:
            return 1;

        case WM_SIZE:
            UiWake(hwnd);
            return 0;

        case WM_MOUSEMOVE:
            UiMouseMove(hwnd, (short)LOWORD(lParam), (short)HIWORD(lParam));
            return 0;

        case WM_MOUSELEAVE:
            UiMouseLeave(hwnd);
            return 0;

        case WM_LBUTTONDOWN:
            UiClick(hwnd, (short)LOWORD(lParam), (short)HIWORD(lParam), false);
            return 0;

        case WM_LBUTTONDBLCLK:
            UiClick(hwnd, (short)LOWORD(lParam), (short)HIWORD(lParam), true);
            return 0;

        case WM_RBUTTONUP:
            UiContext(hwnd, (short)LOWORD(lParam), (short)HIWORD(lParam));
            return 0;

        case WM_MOUSEWHEEL:
            gScrollTarget -= (short)HIWORD(wParam) / 120.0f * Sc(CardH + CardGap) * 0.6f;
            UiWake(hwnd);
            return 0;

        case WM_KEYDOWN:
            UiKey(hwnd, wParam);
            return 0;

        case WM_DWMCOMPOSITIONCHANGED:
            // стекло включили или выключили: тема та же, фон перерисуется (без DWM — небо Windows 7)
            UiApplyGlass(hwnd);
            gBgTheme = -1;
            UiWake(hwnd);
            return 0;

        case WM_GETMINMAXINFO:
        {
            MINMAXINFO* info = (MINMAXINFO*)lParam;

            info->ptMinTrackSize = { (LONG)Sc(760), (LONG)Sc(480) };
            return 0;
        }

        case WM_TIMER:
            if (wParam == UiTimer)
            {
                UiTick(hwnd);
                return 0;
            }

            if (wParam == StateTimer && ReapRunning())
            {
                RefreshStates();
                UiWake(hwnd);
            }

            // пульс работающей машины
            if (wParam == StateTimer && !gRunning.empty())
            {
                UiWake(hwnd);
            }
            return 0;

        case WM_COMMAND:
            if (LOWORD(wParam) == IdVmList)
            {
                if (HIWORD(wParam) == LBN_DBLCLK)
                {
                    StartVm(hwnd);
                }
                else if (HIWORD(wParam) == LBN_SELCHANGE)
                {
                    UpdateDetails();
                }

                return 0;
            }

            Command(hwnd, LOWORD(wParam));
            UiWake(hwnd);
            return 0;

        case WM_DESTROY:
            KillTimer(hwnd, StateTimer);
            PostQuitMessage(0);
            return 0;
        }

        return DefWindowProcW(hwnd, message, wParam, lParam);
    }

}



int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int showCommand)
{
    // Объявляем менеджер DPI-aware до создания HWND: иначе Windows bitmap-stretch-ит
    // готовое окно при системном масштабировании, из-за чего текст и иконки размываются.
    SetProcessDPIAware();

    INITCOMMONCONTROLSEX common{ sizeof(common), ICC_LISTVIEW_CLASSES | ICC_STANDARD_CLASSES | ICC_TAB_CLASSES | ICC_DATE_CLASSES };

    InitCommonControlsEx(&common);

    NONCLIENTMETRICSW metrics{ sizeof(metrics) };

    SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(metrics), &metrics, 0);

    gFont = CreateFontIndirectW(&metrics.lfMessageFont);

    LOGFONTW bold = metrics.lfMessageFont;

    bold.lfWeight = FW_SEMIBOLD;
    gBold = CreateFontIndirectW(&bold);

    LOGFONTW title = metrics.lfMessageFont;

    title.lfHeight = title.lfHeight * 3 / 2;
    title.lfWeight = FW_SEMIBOLD;
    gTitle = CreateFontIndirectW(&title);
    gMono = CreateFontW(-14, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
        OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, FIXED_PITCH, L"Consolas");

    wchar_t path[MAX_PATH] = {};

    GetModuleFileNameW(nullptr, path, MAX_PATH);

    gExeDir = fs::path(path).parent_path();

    WNDCLASSEXW mainClass{ sizeof(mainClass) };

    mainClass.lpfnWndProc = MainProc;
    mainClass.style = CS_DBLCLKS;
    mainClass.hInstance = instance;
    mainClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    mainClass.hIcon = LoadIconW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(1));
    mainClass.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    mainClass.lpszClassName = MainClass;

    WNDCLASSEXW formClass = mainClass;

    formClass.lpfnWndProc = FormProc;
    formClass.lpszClassName = FormClass;

    WNDCLASSEXW diskClass = mainClass;

    diskClass.lpfnWndProc = DiskFormProc;
    diskClass.lpszClassName = DiskFormClass;

    WNDCLASSEXW detailsClass = mainClass;

    detailsClass.lpfnWndProc = DetailsProc;
    detailsClass.lpszClassName = DetailsClass;
    detailsClass.hbrBackground = nullptr;

    mainClass.hbrBackground = nullptr;

    if (!RegisterClassExW(&mainClass) || !RegisterClassExW(&formClass) || !RegisterClassExW(&diskClass) ||
        !RegisterClassExW(&detailsClass))
    {
        return 1;
    }

    Gdiplus::GdiplusStartupInput gdiplusInput;
    ULONG_PTR gdiplusToken = 0;

    Gdiplus::GdiplusStartup(&gdiplusToken, &gdiplusInput, nullptr);

    // размер — от DPI: на экране со 150% окно не должно быть мелким
    {
        HDC screen = GetDC(nullptr);
        gScale = GetDeviceCaps(screen, LOGPIXELSX) / 96.0f;
        ReleaseDC(nullptr, screen);
    }

    // на маленьком экране окно не должно вылезать за край
    RECT workArea{ 0, 0, 1920, 1080 };

    SystemParametersInfoW(SPI_GETWORKAREA, 0, &workArea, 0);

    int startW = std::min((int)Sc(1120), (int)(workArea.right - workArea.left));
    int startH = std::min((int)Sc(720), (int)(workArea.bottom - workArea.top));

    gMain = CreateWindowExW(0, MainClass, L"Dimobox Virtual PC",
        WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
        CW_USEDEFAULT, CW_USEDEFAULT, startW, startH,
        nullptr, nullptr, instance, nullptr);

    if (!gMain)
    {
        return 1;
    }

    ShowWindow(gMain, showCommand);
    UpdateWindow(gMain);

    // Ctrl+N — новая ВМ
    ACCEL accel[] = { { FCONTROL | FVIRTKEY, 'N', IdNew }, { FVIRTKEY, VK_F5, IdRefresh }, { FVIRTKEY, VK_F1, IdGuide } };

    HACCEL table = CreateAcceleratorTableW(accel, 3);

    MSG msg;

    while (GetMessageW(&msg, nullptr, 0, 0) > 0)
    {
        if (TranslateAcceleratorW(gMain, table, &msg))
        {
            continue;
        }

        if (!IsDialogMessageW(gMain, &msg))
        {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }

    DestroyAcceleratorTable(table);

    for (Running& r : gRunning)
    {
        CloseHandle(r.process);
    }

    DeleteObject(gFont);
    DeleteObject(gMono);
    DeleteObject(gBold);
    DeleteObject(gTitle);

    return (int)msg.wParam;
}
