// Гостевые дополнения Dimobox: синхронизация часов (после восстановления снимка) и размер экрана.
// Use the separate DRIVERS.EXE for device and OS specific packages.
// Одна 32-битная программа без CRT для Windows 95 … 11:
//   DimoboxTools.exe            — установка (копия в папку Windows, служба на NT, автозапуск на 9x)
//   DimoboxTools.exe /uninstall — удаление
//   /service — служба NT (часы), /display — сеанс пользователя NT (экран), /run — Win9x (часы и экран)
// Связь с эмулятором — служебный порт 5658h (IN EAX, DX; EAX = 'VMXh'), см. PcCpu::Backdoor.
// Сборка через guest/tools/build-legacy.ps1 с WDK 7.1.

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

// Device selection lives in DRIVERS.EXE. Never change OS trust policy.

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
        int i;
        for (i = 0; i < 20 && !svc; i++)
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
    // Do not change dial-up or the default route when installing guest tools.
    if (Query(CMD_TIME, &a, &b, &c))
    {
        Message(L"Dimobox Tools installed. Open DRIVERS.EXE on the guest CD to select a driver.",
            L"Dimobox Tools installed. Open DRIVERS.EXE on the guest CD to select a driver.", MB_ICONINFORMATION);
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

    if (Has(line, "/optimize") || Has(line, "/driver"))
    {
        MessageBoxA(0, "For compatible drivers open DRIVERS.EXE on the guest CD. No settings have been changed.",
            "Dimobox Guest Tools", MB_ICONINFORMATION);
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
