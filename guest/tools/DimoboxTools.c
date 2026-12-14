// Гостевые дополнения Dimobox: синхронизация часов (после восстановления снимка) и размер экрана.
// Определяет систему и ставит подходящий видеодрайвер с диска (папки DRIVERS и WIN9X).
// Одна 32-битная программа без CRT для Windows 95 … 11:
//   DimoboxTools.exe            — установка (копия в папку Windows, служба на NT, автозапуск на 9x)
//   DimoboxTools.exe /uninstall — удаление
//   /service — служба NT (часы), /display — сеанс пользователя NT (экран), /run — Win9x (часы и экран)
// Связь с эмулятором — служебный порт 5658h (IN EAX, DX; EAX = 'VMXh'), см. PcCpu::Backdoor.
// Сборка: guest/tools/build.cmd

#include <windows.h>
#include <shellapi.h>

#pragma function(memset)
void* __cdecl memset(void* d, int c, size_t n)
{
    unsigned char* p = (unsigned char*)d;

    while (n--)
    {
        *p++ = (unsigned char)c;
    }

    return d;
}

#define CMD_TIME 0x44420001u
#define CMD_SCREEN 0x44420002u
#define CMD_RESCAN 0x44420003u
#define ANSWER 0x4F4D4944u

// ---- служебный порт ----

// не Dimobox (или порт закрыт): IN из кольца 3 даёт исключение — пропустить команду, EDX = 0
static EXCEPTION_DISPOSITION __cdecl PortFault(EXCEPTION_RECORD* rec, void* frame, CONTEXT* ctx, void* dispatch)
{
    (void)frame;
    (void)dispatch;

    if (!(rec->ExceptionFlags & 6) && *(unsigned char*)ctx->Eip == 0xED)
    {
        ctx->Eip++;
        ctx->Edx = 0;
        return ExceptionContinueExecution;
    }

    return ExceptionContinueSearch;
}

static int Query(DWORD command, DWORD* a, DWORD* b, DWORD* c)
{
    DWORD ra, rb, rc, rd;

    __asm
    {
        push offset PortFault
        push dword ptr fs:[0]
        mov dword ptr fs:[0], esp
        push ebx
        mov eax, 564D5868h
        mov ecx, command
        mov edx, 5658h
        xor ebx, ebx
        in eax, dx
        mov ra, eax
        mov rb, ebx
        mov rc, ecx
        mov rd, edx
        pop ebx
        mov eax, [esp]
        mov dword ptr fs:[0], eax
        add esp, 8
    }

    *a = ra;
    *b = rb;
    *c = rc;
    return rd == ANSWER;
}

// ---- часы ----

// Эмулятор отдаёт местное время машины (как в CMOS): выставить такое же местное время гостю,
// если оно разошлось больше чем на 2 с (восстановление снимка, пауза, медленная машина)
static void SyncTime(void)
{
    DWORD seconds, high, micro;
    ULARGE_INTEGER host, guest;
    SYSTEMTIME st;
    FILETIME ft;
    unsigned __int64 diff;

    if (!Query(CMD_TIME, &seconds, &high, &micro))
    {
        return;
    }

    host.QuadPart = UInt32x32To64(seconds, 10000000u) + 116444736000000000ull + UInt32x32To64(micro, 10u);

    GetLocalTime(&st);
    SystemTimeToFileTime(&st, &ft);
    guest.LowPart = ft.dwLowDateTime;
    guest.HighPart = ft.dwHighDateTime;

    diff = host.QuadPart > guest.QuadPart ? host.QuadPart - guest.QuadPart : guest.QuadPart - host.QuadPart;

    if (diff < 20000000ull)
    {
        return;
    }

    ft.dwLowDateTime = host.LowPart;
    ft.dwHighDateTime = host.HighPart;

    if (FileTimeToSystemTime(&ft, &st))
    {
        // SetLocalTime сам включает право SE_SYSTEMTIME_NAME
        SetLocalTime(&st);
    }
}

// ---- экран ----

static DWORD lastW, lastH, stable, failedW, failedH;

// эмулятор просит размер (окно ПК или экран телефона): сменить режим, если такой есть у видеодрайвера
static void SyncScreen(void)
{
    DWORD w, h, unused;
    DEVMODEA dm;

    if (!Query(CMD_SCREEN, &w, &h, &unused) || w < 640 || h < 480 || w > 8192 || h > 8192)
    {
        stable = 0;
        return;
    }

    // окно ещё тянут — дождаться 2 одинаковых ответов подряд
    if (w != lastW || h != lastH)
    {
        lastW = w;
        lastH = h;
        stable = 0;
        return;
    }

    if (++stable < 2 || (w == failedW && h == failedH))
    {
        return;
    }

    if ((DWORD)GetSystemMetrics(SM_CXSCREEN) == w && (DWORD)GetSystemMetrics(SM_CYSCREEN) == h)
    {
        return;
    }

    memset(&dm, 0, sizeof(dm));
    dm.dmSize = sizeof(dm);
    dm.dmPelsWidth = w;
    dm.dmPelsHeight = h;
    dm.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT;

    if (ChangeDisplaySettingsA(&dm, CDS_TEST) != DISP_CHANGE_SUCCESSFUL)
    {
        // точного режима нет (драйверы со списком режимов): самый большой из списка, что помещается в окно
        DEVMODEA cur, best, m;
        DWORD bestArea = 0;
        DWORD i;

        memset(&cur, 0, sizeof(cur));
        cur.dmSize = sizeof(cur);
        EnumDisplaySettingsA(0, ENUM_CURRENT_SETTINGS, &cur);

        for (i = 0;; i++)
        {
            memset(&m, 0, sizeof(m));
            m.dmSize = sizeof(m);

            if (!EnumDisplaySettingsA(0, i, &m))
            {
                break;
            }

            if (m.dmBitsPerPel == cur.dmBitsPerPel && m.dmPelsWidth <= w && m.dmPelsHeight <= h &&
                m.dmPelsWidth >= 640 && m.dmPelsWidth * m.dmPelsHeight > bestArea)
            {
                best = m;
                bestArea = m.dmPelsWidth * m.dmPelsHeight;
            }
        }

        if (bestArea && (best.dmPelsWidth != cur.dmPelsWidth || best.dmPelsHeight != cur.dmPelsHeight))
        {
            dm.dmPelsWidth = best.dmPelsWidth;
            dm.dmPelsHeight = best.dmPelsHeight;
        }
        else
        {
            failedW = w;
            failedH = h;
            return;
        }
    }

    if (ChangeDisplaySettingsA(&dm, 0) != DISP_CHANGE_SUCCESSFUL)
    {
        // режима нет (стандартный драйвер Win10 и т.п.) — не пробовать тот же размер каждую секунду
        failedW = w;
        failedH = h;
    }
}

// эмулятор подключил диск на ходу (общая папка) — Windows пересматривает устройства, диск появляется без перезагрузки
typedef DWORD(WINAPI* LocateDevNodeFn)(PDWORD, const char*, ULONG);
typedef DWORD(WINAPI* ReenumerateFn)(DWORD, ULONG);

static void SyncDevices(void)
{
    DWORD need = 0, b, c, root = 0;
    HMODULE cfg;
    LocateDevNodeFn locate;
    ReenumerateFn reenumerate;

    if (!Query(CMD_RESCAN, &need, &b, &c) || !need)
    {
        return;
    }

    cfg = LoadLibraryA("cfgmgr32.dll");
    locate = cfg ? (LocateDevNodeFn)GetProcAddress(cfg, "CM_Locate_DevNodeA") : 0;
    reenumerate = cfg ? (ReenumerateFn)GetProcAddress(cfg, "CM_Reenumerate_DevNode") : 0;

    if (locate && reenumerate && locate(&root, 0, 0) == 0)
    {
        reenumerate(root, 0);
    }
}

// ---- служба NT (функции advapi32 — через GetProcAddress: на Win9x их нет) ----

typedef SC_HANDLE(WINAPI* OpenSCManagerFn)(LPCSTR, LPCSTR, DWORD);
typedef SC_HANDLE(WINAPI* CreateServiceFn)(SC_HANDLE, LPCSTR, LPCSTR, DWORD, DWORD, DWORD, DWORD, LPCSTR, LPCSTR, LPDWORD, LPCSTR, LPCSTR, LPCSTR);
typedef SC_HANDLE(WINAPI* OpenServiceFn)(SC_HANDLE, LPCSTR, DWORD);
typedef BOOL(WINAPI* StartServiceFn)(SC_HANDLE, DWORD, LPCSTR*);
typedef BOOL(WINAPI* ControlServiceFn)(SC_HANDLE, DWORD, LPSERVICE_STATUS);
typedef BOOL(WINAPI* DeleteServiceFn)(SC_HANDLE);
typedef BOOL(WINAPI* CloseServiceHandleFn)(SC_HANDLE);
typedef BOOL(WINAPI* DispatcherFn)(const SERVICE_TABLE_ENTRYA*);
typedef SERVICE_STATUS_HANDLE(WINAPI* RegisterHandlerFn)(LPCSTR, LPHANDLER_FUNCTION);
typedef BOOL(WINAPI* SetStatusFn)(SERVICE_STATUS_HANDLE, LPSERVICE_STATUS);

static HMODULE advapi;
static SERVICE_STATUS_HANDLE statusHandle;
static SERVICE_STATUS status;
static HANDLE stopEvent;

static FARPROC Api(const char* name)
{
    if (!advapi)
    {
        advapi = LoadLibraryA("advapi32.dll");
    }

    return advapi ? GetProcAddress(advapi, name) : 0;
}

static void WINAPI ServiceControl(DWORD control)
{
    if (control == SERVICE_CONTROL_STOP || control == SERVICE_CONTROL_SHUTDOWN)
    {
        status.dwCurrentState = SERVICE_STOP_PENDING;
        SetEvent(stopEvent);
    }

    ((SetStatusFn)Api("SetServiceStatus"))(statusHandle, &status);
}

static void WINAPI ServiceMain(DWORD argc, LPSTR* argv)
{
    (void)argc;
    (void)argv;

    statusHandle = ((RegisterHandlerFn)Api("RegisterServiceCtrlHandlerA"))("DimoboxTools", ServiceControl);

    if (!statusHandle)
    {
        return;
    }

    stopEvent = CreateEventA(0, TRUE, FALSE, 0);
    status.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    status.dwCurrentState = SERVICE_RUNNING;
    status.dwControlsAccepted = SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN;
    ((SetStatusFn)Api("SetServiceStatus"))(statusHandle, &status);

    SyncTime();

    while (WaitForSingleObject(stopEvent, 1000) == WAIT_TIMEOUT)
    {
        SyncTime();
        SyncDevices();
    }

    status.dwCurrentState = SERVICE_STOPPED;
    ((SetStatusFn)Api("SetServiceStatus"))(statusHandle, &status);
}

// ---- видеодрайвер ----

static int IsNt(void);
static void Append(char* d, const char* s);

typedef BOOL(WINAPI* IsWow64Fn)(HANDLE, PBOOL);

// выполнить и дождаться (скрытое окно); код выхода или -1
static DWORD RunWait(char* line)
{
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    DWORD code = (DWORD)-1;

    memset(&si, 0, sizeof(si));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;

    if (CreateProcessA(0, line, 0, 0, FALSE, 0, 0, 0, &si, &pi))
    {
        WaitForSingleObject(pi.hProcess, 120000);
        GetExitCodeProcess(pi.hProcess, &code);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }

    return code;
}

static int Exists(const char* path)
{
    return GetFileAttributesA(path) != 0xFFFFFFFFu;
}

// Подобрать драйвер под систему и видеокарту ВМ. silent — без сообщений (вызов с /driver)
//   Win9x                       — WIN9X (всегда, разрешения и 32 бита; ставится вручную: инструкция на диске)
//   XP, 2000 + VMware SVGA      — DRIVERS\XDDM32 / XDDM64, если есть на диске (без 3D)
//   Vista … 11 + VMware SVGA 3D — DRIVERS\VM3D32 / VM3D64 через pnputil
static const WCHAR* InstallDriver(int silent)
{
    static const WCHAR* none = L"";
    char dir[MAX_PATH], inf[MAX_PATH], tool[MAX_PATH], line[MAX_PATH * 3];
    DWORD a = 0, b = 0, c = 0, version = GetVersion();
    int major = version & 0xFF;
    BOOL wow = FALSE;
    IsWow64Fn isWow = (IsWow64Fn)GetProcAddress(GetModuleHandleA("kernel32.dll"), "IsWow64Process");
    char* slash = dir;
    char* s;

    (void)silent;
    GetModuleFileNameA(0, dir, MAX_PATH);

    for (s = dir; *s; s++)
    {
        if (*s == '\\')
        {
            slash = s;
        }
    }

    *slash = 0;

    if (isWow)
    {
        isWow(GetCurrentProcess(), &wow);
    }

    if (!IsNt())
    {
        return L"\n\nВидео: для Windows 95/98/ME поставьте драйвер из папки WIN9X на этом диске (инструкция — README_RU.txt).";
    }

    // видеокарта VMware SVGA у этой ВМ? (команда GETVERSION: в EBX магия)
    Query(10, &a, &b, &c);

    if (b != 0x564D5868u)
    {
        return L"\n\nВидео: 3D работает с видеокартой «VMware SVGA 3D»: выберите её в настройках ВМ и запустите установку ещё раз.";
    }

    lstrcpyA(inf, dir);

    if (major >= 6)
    {
        Append(inf, wow ? "\\DRIVERS\\VM3D64\\vm3d.inf" : "\\DRIVERS\\VM3D32\\vm3d.inf");
    }
    else
    {
        Append(inf, wow ? "\\DRIVERS\\XDDM64\\vmx_svga.inf" : "\\DRIVERS\\XDDM32\\vmx_svga.inf");
    }

    if (!Exists(inf))
    {
        return major >= 6 ? L"\n\nВидео: на этом диске нет драйвера 3D для вашей системы." :
            L"\n\nВидео: драйвера для этой версии Windows на диске нет.";
    }

    // XP, 2000: установщик устройств Windows (newdev.dll) сразу заменит драйвер видеокарты
    if (major < 6)
    {
        typedef BOOL(WINAPI* UpdateFn)(HWND, LPCSTR, LPCSTR, DWORD, PBOOL);
        static const char* const ids[] = { "PCI\\VEN_15AD&DEV_0405&SUBSYS_040515AD&REV_00", "PCI\\VEN_15AD&DEV_0405&SUBSYS_00000000&REV_00", "PCI\\VEN_15AD&DEV_0405" };
        HMODULE newdev = LoadLibraryA("newdev.dll");
        UpdateFn update = newdev ? (UpdateFn)GetProcAddress(newdev, "UpdateDriverForPlugAndPlayDevicesA") : 0;
        BOOL reboot = FALSE;
        int i;

        for (i = 0; update && i < 3; i++)
        {
            if (update(0, ids[i], inf, 1 /* INSTALLFLAG_FORCE */, &reboot))
            {
                return L"\n\nВидеодрайвер установлен. Перезагрузите машину, чтобы включить 3D.";
            }
        }

        return L"\n\nВидеодрайвер поставить не удалось: обновите драйвер видеокарты вручную из папки DRIVERS\\XDDM32 на этом диске.";
    }

    // 32-битная программа в 64-битной Windows: настоящий pnputil лежит в Sysnative
    GetWindowsDirectoryA(tool, MAX_PATH);
    Append(tool, wow ? "\\Sysnative\\pnputil.exe" : "\\System32\\pnputil.exe");

    line[0] = '"';
    line[1] = 0;
    Append(line, tool);
    Append(line, "\" -i -a \"");
    Append(line, inf);
    Append(line, "\"");

    return RunWait(line) == 0 ? L"\n\nВидеодрайвер установлен. Перезагрузите машину, чтобы включить 3D." :
        L"\n\nВидеодрайвер поставить не удалось: обновите драйвер видеокарты вручную из папки DRIVERS на этом диске.";
}

// ---- ускорение Windows в машине (спрашивается при установке, или DimoboxTools.exe /optimize) ----
// Один виртуальный процессор: фоновая работа Windows (индексация, Superfetch, телеметрия, антивирус, плановые задачи)
// минутами занимает его целиком — на телефоне из-за неё тормозят Пуск и Проводник. TabletInputService НЕ трогать: сенсор.

typedef BOOL(WINAPI* ChangeServiceConfigFn)(SC_HANDLE, DWORD, DWORD, DWORD, LPCSTR, LPCSTR, LPDWORD, LPCSTR, LPCSTR, LPCSTR, LPCSTR);

static void DisableServices(void)
{
    static const char* const names[] = { "SysMain", "WSearch", "DiagTrack", "dmwappushservice", "WerSvc", "MapsBroker", "TrkWks",
        "WMPNetworkSvc", "RemoteRegistry", "PcaSvc", "DPS", "WdiServiceHost", "WdiSystemHost", "wscsvc", "XblAuthManager", "XblGameSave",
        "XboxNetApiSvc", "XboxGipSvc", "RetailDemo", "lfsvc", "WbioSrvc", "Fax", "ERSvc", "Browser", "srservice", "helpsvc", 0 };
    SC_HANDLE scm = ((OpenSCManagerFn)Api("OpenSCManagerA"))(0, 0, SC_MANAGER_ALL_ACCESS);
    ChangeServiceConfigFn change = (ChangeServiceConfigFn)Api("ChangeServiceConfigA");
    int i;

    if (!scm)
    {
        return;
    }

    for (i = 0; names[i]; i++)
    {
        SC_HANDLE svc = ((OpenServiceFn)Api("OpenServiceA"))(scm, names[i], SERVICE_ALL_ACCESS);

        if (svc)
        {
            SERVICE_STATUS st;

            change(svc, SERVICE_NO_CHANGE, SERVICE_DISABLED, SERVICE_NO_CHANGE, 0, 0, 0, 0, 0, 0, 0);
            ((ControlServiceFn)Api("ControlService"))(svc, SERVICE_CONTROL_STOP, &st);
            ((CloseServiceHandleFn)Api("CloseServiceHandle"))(svc);
        }
    }

    ((CloseServiceHandleFn)Api("CloseServiceHandle"))(scm);
}

// 32-битная программа в 64-битной Windows: настоящая ветка реестра (KEY_WOW64_64KEY) и настоящие программы (Sysnative)
static void RegDword(HKEY root, const char* path, const char* name, DWORD value)
{
    HKEY key;

    if (RegCreateKeyExA(root, path, 0, 0, 0, KEY_SET_VALUE | 0x100, 0, &key, 0) == ERROR_SUCCESS)
    {
        RegSetValueExA(key, name, 0, REG_DWORD, (const BYTE*)&value, 4);
        RegCloseKey(key);
    }
}

static void RegText(HKEY root, const char* path, const char* name, const char* value)
{
    HKEY key;

    if (RegCreateKeyExA(root, path, 0, 0, 0, KEY_SET_VALUE | 0x100, 0, &key, 0) == ERROR_SUCCESS)
    {
        RegSetValueExA(key, name, 0, REG_SZ, (const BYTE*)value, lstrlenA(value) + 1);
        RegCloseKey(key);
    }
}

static void Tool(const char* program, const char* args)
{
    char line[MAX_PATH * 2];
    BOOL wow = FALSE;
    IsWow64Fn isWow = (IsWow64Fn)GetProcAddress(GetModuleHandleA("kernel32.dll"), "IsWow64Process");

    if (isWow)
    {
        isWow(GetCurrentProcess(), &wow);
    }

    GetWindowsDirectoryA(line, MAX_PATH);
    Append(line, wow ? "\\Sysnative\\" : "\\System32\\");
    Append(line, program);
    Append(line, " ");
    Append(line, args);
    RunWait(line);
}

static void Optimize(void)
{
    static const char* const tasks[] = {
        "\\Microsoft\\Windows\\Defrag\\ScheduledDefrag",
        "\\Microsoft\\Windows\\Application Experience\\Microsoft Compatibility Appraiser",
        "\\Microsoft\\Windows\\Application Experience\\ProgramDataUpdater",
        "\\Microsoft\\Windows\\Application Experience\\StartupAppTask",
        "\\Microsoft\\Windows\\Autochk\\Proxy",
        "\\Microsoft\\Windows\\Customer Experience Improvement Program\\Consolidator",
        "\\Microsoft\\Windows\\Customer Experience Improvement Program\\UsbCeip",
        "\\Microsoft\\Windows\\Customer Experience Improvement Program\\KernelCeipTask",
        "\\Microsoft\\Windows\\DiskDiagnostic\\Microsoft-Windows-DiskDiagnosticDataCollector",
        "\\Microsoft\\Windows\\Maintenance\\WinSAT",
        "\\Microsoft\\Windows\\Windows Error Reporting\\QueueReporting",
        "\\Microsoft\\Windows\\Windows Defender\\Windows Defender Scheduled Scan",
        "\\Microsoft\\Windows\\Windows Defender\\Windows Defender Cache Maintenance",
        "\\Microsoft\\Windows\\Windows Defender\\Windows Defender Cleanup",
        "\\Microsoft\\Windows\\Windows Defender\\Windows Defender Verification",
        0 };
    static const char mm[] = "SYSTEM\\CurrentControlSet\\Control\\Session Manager\\Memory Management\\PrefetchParameters";
    static const char adv[] = "Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Advanced";
    static const char desk[] = "Control Panel\\Desktop";
    int i;
    int major = GetVersion() & 0xFF;
    ANIMATIONINFO anim;
    HKEY key;
    static const BYTE mask[8] = { 0x90, 0x12, 0x01, 0x80, 0x10, 0x00, 0x00, 0x00 };   // эффекты: только необходимое

    // оформление — и для текущего пользователя сразу, и в реестре
    anim.cbSize = sizeof(anim);
    anim.iMinAnimate = 0;
    SystemParametersInfoA(SPI_SETANIMATION, sizeof(anim), &anim, SPIF_UPDATEINIFILE | SPIF_SENDCHANGE);
    SystemParametersInfoA(SPI_SETDRAGFULLWINDOWS, 0, 0, SPIF_UPDATEINIFILE | SPIF_SENDCHANGE);
    SystemParametersInfoA(SPI_SETMENUSHOWDELAY, 0, 0, SPIF_UPDATEINIFILE | SPIF_SENDCHANGE);
    SystemParametersInfoA(0x1003 /* SPI_SETMENUANIMATION */, 0, 0, SPIF_UPDATEINIFILE | SPIF_SENDCHANGE);
    SystemParametersInfoA(0x1005 /* SPI_SETCOMBOBOXANIMATION */, 0, 0, SPIF_UPDATEINIFILE | SPIF_SENDCHANGE);
    SystemParametersInfoA(0x1007 /* SPI_SETLISTBOXSMOOTHSCROLLING */, 0, 0, SPIF_UPDATEINIFILE | SPIF_SENDCHANGE);
    SystemParametersInfoA(0x1015 /* SPI_SETSELECTIONFADE */, 0, 0, SPIF_UPDATEINIFILE | SPIF_SENDCHANGE);
    SystemParametersInfoA(0x1017 /* SPI_SETTOOLTIPANIMATION */, 0, 0, SPIF_UPDATEINIFILE | SPIF_SENDCHANGE);
    RegText(HKEY_CURRENT_USER, desk, "MenuShowDelay", "0");
    RegText(HKEY_CURRENT_USER, desk, "DragFullWindows", "0");
    RegText(HKEY_CURRENT_USER, "Control Panel\\Desktop\\WindowMetrics", "MinAnimate", "0");

    if (RegCreateKeyExA(HKEY_CURRENT_USER, desk, 0, 0, 0, KEY_SET_VALUE, 0, &key, 0) == ERROR_SUCCESS)
    {
        RegSetValueExA(key, "UserPreferencesMask", 0, REG_BINARY, mask, sizeof(mask));
        RegCloseKey(key);
    }

    RegDword(HKEY_CURRENT_USER, "Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\VisualEffects", "VisualFXSetting", 2);
    RegDword(HKEY_CURRENT_USER, adv, "TaskbarAnimations", 0);
    RegDword(HKEY_CURRENT_USER, adv, "ListviewAlphaSelect", 0);
    RegDword(HKEY_CURRENT_USER, adv, "ListviewShadow", 0);
    RegDword(HKEY_CURRENT_USER, "Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize", "EnableTransparency", 0);
    RegDword(HKEY_CURRENT_USER, "Software\\Microsoft\\Windows\\CurrentVersion\\BackgroundAccessApplications", "GlobalUserDisabled", 1);
    RegDword(HKEY_CURRENT_USER, "Software\\Microsoft\\Windows\\CurrentVersion\\ContentDeliveryManager", "SilentInstalledAppsEnabled", 0);
    RegDword(HKEY_CURRENT_USER, "Software\\Microsoft\\Windows\\CurrentVersion\\ContentDeliveryManager", "SubscribedContentEnabled", 0);
    RegDword(HKEY_CURRENT_USER, "Software\\Microsoft\\Windows\\CurrentVersion\\ContentDeliveryManager", "SystemPaneSuggestionsEnabled", 0);
    RegDword(HKEY_CURRENT_USER, "Software\\Microsoft\\Windows\\CurrentVersion\\Search", "BingSearchEnabled", 0);

    if (!IsNt())
    {
        return;
    }

    DisableServices();

    // только для этой машины: упреждающая загрузка, телеметрия, антивирус (пока Windows разрешает), автообновления
    RegDword(HKEY_LOCAL_MACHINE, mm, "EnablePrefetcher", 0);
    RegDword(HKEY_LOCAL_MACHINE, mm, "EnableSuperfetch", 0);
    RegDword(HKEY_LOCAL_MACHINE, "SOFTWARE\\Policies\\Microsoft\\Windows\\DataCollection", "AllowTelemetry", 0);
    RegDword(HKEY_LOCAL_MACHINE, "SOFTWARE\\Policies\\Microsoft\\Windows\\Windows Search", "AllowCortana", 0);
    RegDword(HKEY_LOCAL_MACHINE, "SOFTWARE\\Policies\\Microsoft\\Windows Defender", "DisableAntiSpyware", 1);
    RegDword(HKEY_LOCAL_MACHINE, "SOFTWARE\\Policies\\Microsoft\\Windows\\WindowsUpdate\\AU", "NoAutoUpdate", 1);
    RegDword(HKEY_LOCAL_MACHINE, "SOFTWARE\\Policies\\Microsoft\\Windows\\OneDrive", "DisableFileSyncNGSC", 1);
    RegDword(HKEY_LOCAL_MACHINE, "SOFTWARE\\Policies\\Microsoft\\Windows\\GameDVR", "AllowGameDVR", 0);
    RegDword(HKEY_LOCAL_MACHINE, "SYSTEM\\CurrentControlSet\\Control\\CrashControl", "AutoReboot", 0);

    if (major >= 6)
    {
        char args[300];

        for (i = 0; tasks[i]; i++)
        {
            lstrcpyA(args, "/change /disable /tn \"");
            Append(args, tasks[i]);
            Append(args, "\"");
            Tool("schtasks.exe", args);
        }

        // загрузка: без меню ожидания после грязного выключения, без файла гибернации (быстрый запуск пишет гигабайт памяти)
        Tool("bcdedit.exe", "/timeout 0");
        Tool("bcdedit.exe", "/set {current} bootstatuspolicy ignoreallfailures");
        Tool("bcdedit.exe", "/set {current} recoveryenabled no");
        Tool("powercfg.exe", "-h off");
    }
    else
    {
        // XP: системы в меню нет — ждать незачем
        Tool("bootcfg.exe", "/timeout 0");
    }
}

// ---- установка ----

static const char RunKey[] = "Software\\Microsoft\\Windows\\CurrentVersion\\Run";

static int IsNt(void)
{
    return !(GetVersion() & 0x80000000u);
}

static int Has(const char* text, const char* word)
{
    for (; *text; text++)
    {
        const char* a = text;
        const char* b = word;

        while (*b && (*a | 0x20) == (*b | 0x20))
        {
            a++;
            b++;
        }

        if (!*b)
        {
            return 1;
        }
    }

    return 0;
}

static void Append(char* d, const char* s)
{
    while (*d)
    {
        d++;
    }

    while ((*d++ = *s++) != 0)
    {
    }
}

static void SetRun(const char* name, const char* command)
{
    HKEY key;

    if (RegCreateKeyA(HKEY_LOCAL_MACHINE, RunKey, &key) == ERROR_SUCCESS)
    {
        if (command)
        {
            RegSetValueExA(key, name, 0, REG_SZ, (const BYTE*)command, lstrlenA(command) + 1);
        }
        else
        {
            RegDeleteValueA(key, name);
        }

        RegCloseKey(key);
    }
}

static void Launch(const char* command)
{
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    char line[MAX_PATH * 2];

    memset(&si, 0, sizeof(si));
    si.cb = sizeof(si);
    lstrcpyA(line, command);

    if (CreateProcessA(0, line, 0, 0, FALSE, 0, 0, 0, &si, &pi))
    {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
}

static void StopOthers(void)
{
    // прежняя копия /run или /display держит файл — попросить её выйти
    HANDLE quit = OpenEventA(EVENT_MODIFY_STATE, FALSE, "DimoboxToolsQuit");

    if (quit)
    {
        SetEvent(quit);
        CloseHandle(quit);
        Sleep(1500);
    }
}

static int Service(int install, const char* command)
{
    SC_HANDLE scm, svc;
    SERVICE_STATUS st;
    int ok = 0;

    scm = ((OpenSCManagerFn)Api("OpenSCManagerA"))(0, 0, SC_MANAGER_ALL_ACCESS);

    if (!scm)
    {
        return 0;
    }

    svc = ((OpenServiceFn)Api("OpenServiceA"))(scm, "DimoboxTools", SERVICE_ALL_ACCESS);

    if (svc)
    {
        ((ControlServiceFn)Api("ControlService"))(svc, SERVICE_CONTROL_STOP, &st);
        Sleep(1500);
        ((DeleteServiceFn)Api("DeleteService"))(svc);
        ((CloseServiceHandleFn)Api("CloseServiceHandle"))(svc);
        svc = 0;
        ok = !install;
    }

    if (install)
    {
        // удалённая служба исчезает не сразу — несколько попыток
        for (int i = 0; i < 20 && !svc; i++)
        {
            svc = ((CreateServiceFn)Api("CreateServiceA"))(scm, "DimoboxTools", "Dimobox Guest Tools", SERVICE_ALL_ACCESS,
                SERVICE_WIN32_OWN_PROCESS, SERVICE_AUTO_START, SERVICE_ERROR_IGNORE, command, 0, 0, 0, 0, 0);

            if (!svc)
            {
                Sleep(500);
            }
        }

        if (svc)
        {
            ((StartServiceFn)Api("StartServiceA"))(svc, 0, 0);
            ((CloseServiceHandleFn)Api("CloseServiceHandle"))(svc);
            ok = 1;
        }
    }

    ((CloseServiceHandleFn)Api("CloseServiceHandle"))(scm);
    return ok;
}

// файл ещё занят прежней версией: на NT работающую программу можно переименовать, старую копию удалить при перезагрузке
static int Replace(const char* self, const char* target)
{
    char old[MAX_PATH + 8];

    if (!IsNt())
    {
        return 0;
    }

    lstrcpyA(old, target);
    Append(old, ".old");
    DeleteFileA(old);

    if (!MoveFileA(target, old))
    {
        return 0;
    }

    MoveFileExA(old, 0, MOVEFILE_DELAY_UNTIL_REBOOT);
    return CopyFileA(self, target, FALSE);
}

// по-русски — только в русской системе (английская Win9x не покажет кириллицу)
static void Message(const WCHAR* ru, const WCHAR* en, UINT flags)
{
    int russian = PRIMARYLANGID(GetUserDefaultLangID()) == LANG_RUSSIAN || GetACP() == 1251;

    MessageBoxW(0, russian ? ru : en, L"Dimobox Guest Tools", flags);
}

static void Install(int remove)
{
    char self[MAX_PATH], target[MAX_PATH], command[MAX_PATH + 32];
    DWORD a, b, c;

    GetModuleFileNameA(0, self, MAX_PATH);
    GetWindowsDirectoryA(target, MAX_PATH);
    Append(target, "\\DimoboxTools.exe");

    // Windows Vista+ с UAC: запущены без прав администратора — перезапуститься с запросом прав
    if (IsNt())
    {
        SC_HANDLE scm = ((OpenSCManagerFn)Api("OpenSCManagerA"))(0, 0, SC_MANAGER_ALL_ACCESS);

        if (!scm && !Has(GetCommandLineA(), "/elevated"))
        {
            HINSTANCE r = ShellExecuteA(0, "runas", self, remove ? "/uninstall /elevated" : "/install /elevated", 0, SW_SHOWNORMAL);

            if ((INT_PTR)r <= 32)
            {
                Message(L"Нужны права администратора: запустите DimoboxTools.exe от имени администратора.", L"Administrator rights are required: run DimoboxTools.exe as administrator.", MB_ICONERROR);
            }

            return;
        }

        if (scm)
        {
            ((CloseServiceHandleFn)Api("CloseServiceHandle"))(scm);
        }
    }

    // прежняя версия держит файл в папке Windows: остановить её до копирования
    StopOthers();

    if (IsNt())
    {
        Service(0, 0);
    }

    if (remove)
    {

        SetRun("DimoboxTools", 0);
        SetRun("DimoboxDisplay", 0);
        Message(L"Гостевые дополнения Dimobox удалены.", L"Dimobox Guest Tools removed.", MB_ICONINFORMATION);
        return;
    }

    if (lstrcmpiA(self, target) != 0 && !CopyFileA(self, target, FALSE) && !Replace(self, target))
    {
        Message(L"Не удалось скопировать DimoboxTools.exe в папку Windows (нужны права администратора).", L"Could not copy DimoboxTools.exe to the Windows folder (administrator rights are required).", MB_ICONERROR);
        return;
    }

    command[0] = '"';
    command[1] = 0;
    Append(command, target);

    if (IsNt())
    {
        Append(command, "\" /service");

        if (!Service(1, command))
        {
            Message(L"Не удалось создать службу DimoboxTools (запустите от имени администратора).", L"Could not create the DimoboxTools service (run as administrator).", MB_ICONERROR);
            return;
        }

        command[lstrlenA(command) - 8] = 0;
        Append(command, "/display");
        SetRun("DimoboxDisplay", command);
    }
    else
    {
        Append(command, "\" /run");
        SetRun("DimoboxTools", command);
    }

    Launch(command);

    if (Query(CMD_TIME, &a, &b, &c))
    {
        WCHAR text[600];
        const WCHAR* video = InstallDriver(0);

        lstrcpyW(text, L"Гостевые дополнения Dimobox установлены.\n\nЧасы сами подстраиваются после быстрого старта (снимка), разрешение экрана — под размер окна.");
        lstrcatW(text, video);
        Message(text, L"Dimobox Guest Tools installed.\n\nThe clock corrects itself after a quick start (restored snapshot), the screen follows the window size.", MB_ICONINFORMATION);

        // только в этой машине и только с согласия: отключаются службы, эффекты и защитник
        {
            int russian = PRIMARYLANGID(GetUserDefaultLangID()) == LANG_RUSSIAN || GetACP() == 1251;

            if (MessageBoxW(0, russian ?
                L"Ускорить Windows в этой машине?\n\nОтключатся: анимации и прозрачность, индексация поиска, Superfetch, телеметрия, плановые задачи обслуживания, автообновления и, если Windows позволит, антивирус Защитник.\n\nДля машин на телефоне и слабых компьютерах это заметно ускоряет работу. Нужна перезагрузка." :
                L"Speed up Windows in this machine?\n\nThis turns off animations and transparency, search indexing, Superfetch, telemetry, scheduled maintenance, automatic updates and, if Windows allows it, Defender antivirus.\n\nThis noticeably helps on phones and slow computers. A restart is required.",
                L"Dimobox Guest Tools", MB_YESNO | MB_ICONQUESTION) == IDYES)
            {
                Optimize();
            }
        }
    }
    else
    {
        Message(L"Гостевые дополнения установлены, но эмулятор Dimobox не отвечает (старая версия или другая программа).", L"Guest Tools installed, but the Dimobox emulator does not answer (old version or another emulator).", MB_ICONWARNING);
    }
}

// ---- фоновая работа в сеансе пользователя (Win9x: часы и экран, NT: только экран) ----

typedef DWORD(WINAPI* RegisterServiceProcessFn)(DWORD, DWORD);

static void Background(int time)
{
    HANDLE quit = CreateEventA(0, TRUE, FALSE, "DimoboxToolsQuit");
    RegisterServiceProcessFn hide;

    if (GetLastError() == ERROR_ALREADY_EXISTS)
    {
        // уже работает
        return;
    }

    // Win9x: не показывать в списке задач по Ctrl+Alt+Del
    hide = (RegisterServiceProcessFn)GetProcAddress(GetModuleHandleA("kernel32.dll"), "RegisterServiceProcess");

    if (hide)
    {
        hide(0, 1);
    }

    while (WaitForSingleObject(quit, 1000) == WAIT_TIMEOUT)
    {
        if (time)
        {
            SyncTime();
        }

        SyncScreen();
    }
}

void __stdcall Start(void)
{
    const char* line = GetCommandLineA();

    // пропустить имя программы
    if (*line == '"')
    {
        for (line++; *line && *line != '"'; line++)
        {
        }
    }

    while (*line && *line != ' ')
    {
        line++;
    }

    if (Has(line, "/optimize"))
    {
        Optimize();
    }
    else if (Has(line, "/driver"))
    {
        InstallDriver(1);
    }
    else if (Has(line, "/service"))
    {
        static const SERVICE_TABLE_ENTRYA table[] = { { "DimoboxTools", ServiceMain }, { 0, 0 } };
        DispatcherFn dispatcher = (DispatcherFn)Api("StartServiceCtrlDispatcherA");

        if (dispatcher)
        {
            dispatcher(table);
        }
    }
    else if (Has(line, "/display"))
    {
        Background(0);
    }
    else if (Has(line, "/run"))
    {
        Background(1);
    }
    else if (Has(line, "/query"))
    {
        // отладка: сырые ответы эмулятора и местное время гостя
        DWORD a = 0, b = 0, c = 0, w = 0, h = 0, u = 0;
        SYSTEMTIME st;
        char text[256];
        int ok = Query(CMD_TIME, &a, &b, &c);

        Query(CMD_SCREEN, &w, &h, &u);
        GetLocalTime(&st);
        wsprintfA(text, "answer %d\ntime %lu:%lu us %lu\nscreen %lux%lu\nguest %02u.%02u.%u %02u:%02u:%02u",
            ok, b, a, c, w, h, st.wDay, st.wMonth, st.wYear, st.wHour, st.wMinute, st.wSecond);
        MessageBoxA(0, text, "Dimobox Guest Tools", MB_ICONINFORMATION);
    }
    else if (Has(line, "/time"))
    {
        SyncTime();
    }
    else
    {
        Install(Has(line, "/uninstall"));
    }

    ExitProcess(0);
}
