// Manual driver selection for Windows 95/98/ME and NT. No CRT, no privilege
// elevation, no service installation. Only opens a folder or an explicit tool.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>

#define ID_VIDEO 101
#define ID_NETWORK 102
#define ID_SOUND 103
#define ID_MODEM 104
#define ID_TOOLS 105
#define ID_GUIDE 106

typedef LONG (WINAPI *RealVersion)(OSVERSIONINFOW*);
typedef void (WINAPI *NativeInfo)(SYSTEM_INFO*);
static HINSTANCE app;
static char root[MAX_PATH], title[192];
static const char *video, *network, *sound;
static int legacy, amd64, unsupported, major, minor;
static int dgpu, svga, rtl, intel, ac97, vesa, hd;
static int ru;
static const char* tr(const char *en, const char *russian)
{
    return ru ? russian : en;
}

static void inventory(void)
{
    OSVERSIONINFOA v;
    OSVERSIONINFOW n;
    SYSTEM_INFO si;
    HMODULE nt;
    NativeInfo info;
    HKEY pci;
    DWORD i;
    char name[256];
    const char* model;
    v.dwOSVersionInfoSize = sizeof(v);
    GetVersionExA(&v);
    legacy = v.dwPlatformId == VER_PLATFORM_WIN32_WINDOWS;
    major = v.dwMajorVersion;
    minor = v.dwMinorVersion;
    nt = GetModuleHandleA("ntdll.dll");
    if (nt && !legacy) {
        RealVersion ver = (RealVersion)GetProcAddress(nt, "RtlGetVersion");
        n.dwOSVersionInfoSize = sizeof(n);
        if (ver && !ver(&n)) {
            major = n.dwMajorVersion;
            minor = n.dwMinorVersion;
            v.dwBuildNumber = n.dwBuildNumber;
        }
    }
    info = (NativeInfo)GetProcAddress(GetModuleHandleA("KERNEL32"), "GetNativeSystemInfo");
    if (info) info(&si); else GetSystemInfo(&si);
    amd64 = !legacy && si.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_AMD64;
    unsupported = !legacy && !amd64 && si.wProcessorArchitecture != PROCESSOR_ARCHITECTURE_INTEL;
    model = legacy ? (minor >= 90 ? "Me" : minor >= 10 ? "98" : "95") :
        major >= 10 ? (v.dwBuildNumber >= 22000 ? "11" : "10") :
        major == 6 ? (minor >= 3 ? "8.1" : minor == 2 ? "8" : minor == 1 ? "7" : "Vista") :
        major == 5 ? (minor == 0 ? "2000" : minor == 1 ? "XP" : "XP x64 / Server 2003") : "NT";
    wsprintfA(title, "Dimobox   /   Windows %s   /   %s", model, unsupported ? "other CPU" : amd64 ? "x64" : "x86");
    if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, legacy ? "Enum\\PCI" :
        "SYSTEM\\CurrentControlSet\\Enum\\PCI", 0, KEY_READ, &pci) != ERROR_SUCCESS) return;
    for (i=0; RegEnumKeyA(pci,i,name,sizeof(name)) == ERROR_SUCCESS; ++i) {
        CharUpperBuffA(name, lstrlenA(name));
        if (lstrlenA(name) < 17) continue;
        name[17] = 0;
        if (!lstrcmpA(name,"VEN_D1B0&DEV_0001")) dgpu = 1;
        if (!lstrcmpA(name,"VEN_15AD&DEV_0405")) svga = 1;
        if (!lstrcmpA(name,"VEN_1234&DEV_1111") || !lstrcmpA(name,"VEN_80EE&DEV_BEEF")) vesa = 1;
        if (!lstrcmpA(name,"VEN_10EC&DEV_8139")) rtl = 1;
        if (!lstrcmpA(name,"VEN_8086&DEV_100E")) intel = 1;
        if (!lstrcmpA(name,"VEN_8086&DEV_2415")) ac97 = 1;
        if (!lstrcmpA(name,"VEN_8086&DEV_2668")) hd = 1;
    }
    RegCloseKey(pci);
}

static void selectDirectories(void)
{
    int modern = major > 6 || (major == 6 && minor >= 2);
    if (unsupported || (!legacy && major < 5)) return;
    if (legacy) {
        if (dgpu || svga || vesa) video = "WIN9X";
        return;
    }
    if (dgpu && !svga && !vesa) {
        if (modern) video = amd64 ? "DRIVERS\\DIMOBOXW" : "DRIVERS\\DIMOW32";
        else video = "DRIVERS\\DIMOBOX";
    } else if (svga && !dgpu && !vesa) {
        if (major > 6 || (major == 6 && minor >= 1))
            video = amd64 ? "DRIVERS\\VM3D64" : "DRIVERS\\VM3D32";
        else if (!amd64) video = "DRIVERS\\XDDM32";
    }
    if (intel && !rtl) {
        if (major == 5 && !amd64) network = "DRIVERS\\E1NT5";
        if (major == 6 && !minor) network = amd64 ? "DRIVERS\\E1V64" : "DRIVERS\\E1V32";
    }
    if (rtl && !intel) {
        if (major == 5) network = "DRIVERS\\RTLNT5";
        if (major == 6 && minor == 1) network = amd64 ? "DRIVERS\\RTL7X64" : "DRIVERS\\RTL7X86";
    }
    if (ac97 && !hd && !amd64 && major == 6 && minor >= 1) sound = "DRIVERS\\AC97X86";
}

static void openItem(HWND hwnd, const char *item)
{
    char path[MAX_PATH];
    if (!item) item = "START.HTM";
    if (lstrlenA(root) + lstrlenA(item) >= MAX_PATH) return;
    lstrcpyA(path,root);
    lstrcatA(path,item);
    if (GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES ||
        (INT_PTR)ShellExecuteA(hwnd,"open",path,0,root,SW_SHOWNORMAL) <= 32)
        MessageBoxA(hwnd,path,"Open manually from the guest CD",MB_ICONINFORMATION);
}

static void control(HWND window, const char *klass, int id, const char *text, int x, int y, int w, int h)
{
    HWND c = CreateWindowA(klass,text,WS_CHILD|WS_VISIBLE|(id ? WS_TABSTOP : 0),x,y,w,h,window,(HMENU)(INT_PTR)id,app,0);
    SendMessageA(c,WM_SETFONT,(WPARAM)GetStockObject(DEFAULT_GUI_FONT),TRUE);
}

static void row(HWND w, int id, int y, const char* label, const char* path)
{
    control(w,"BUTTON",id,label,18,y,184,30);
    control(w,"STATIC",0,path ? path : tr("Windows driver or manual selection","Штатный драйвер или ручной выбор"),216,y+8,302,22);
}

static LRESULT CALLBACK windowProc(HWND w, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_CREATE:
        control(w,"STATIC",0,tr("Check the device ID before installing a driver. Buttons open folders or instructions.",
            "Сверьте ID устройства перед установкой. Кнопки открывают папки или инструкции."),18,14,472,34);
        row(w,ID_VIDEO,52,tr("Display","Видео"),video);
        row(w,ID_NETWORK,92,tr("Network","Сеть"),network);
        row(w,ID_SOUND,132,tr("Sound","Звук"),sound);
        row(w,ID_MODEM,172,tr("Dial-up modem","Модем"),"COM2   /   555   /   PPP");
        control(w,"BUTTON",ID_GUIDE,tr("All drivers and instructions","Все драйверы и инструкции"),18,222,226,32);
        control(w,"BUTTON",ID_TOOLS,tr("Install guest tools","Установить дополнения"),254,222,226,32);
        if (unsupported || (!legacy && major < 5)) EnableWindow(GetDlgItem(w,ID_TOOLS),FALSE);
        return 0;
    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case ID_VIDEO: openItem(w,video); break;
        case ID_NETWORK: openItem(w,network); break;
        case ID_SOUND: openItem(w,sound); break;
        case ID_MODEM: openItem(w,"MODEM.TXT"); break;
        case ID_GUIDE: openItem(w,"START.HTM"); break;
        case ID_TOOLS: openItem(w,"DimoboxTools.exe"); break;
        }
        return 0;
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcA(w,msg,wp,lp);
}

void __stdcall Start(void)
{
    WNDCLASSA wc;
    HWND w;
    MSG msg;
    RECT rect;
    int i;
    app = GetModuleHandleA(0);
    ru = GetACP() == 1251;
    i = GetModuleFileNameA(0,root,MAX_PATH);
    if (i <= 0 || i >= MAX_PATH) ExitProcess(1);
    while (i && root[i-1] != '\\') --i;
    root[i] = 0;
    inventory();
    selectDirectories();
    wc.style = 0; wc.lpfnWndProc = windowProc; wc.cbClsExtra = wc.cbWndExtra = 0; wc.hInstance = app;
    wc.hIcon = LoadIconA(0,IDI_APPLICATION);
    wc.hCursor = LoadCursorA(0,IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    wc.lpszMenuName = 0; wc.lpszClassName = "DimoboxDriverGuide";
    if (!RegisterClassA(&wc)) ExitProcess(1);
    rect.left = rect.top = 0; rect.right = 500; rect.bottom = 272;
    AdjustWindowRect(&rect, WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX, FALSE);
    w = CreateWindowA(wc.lpszClassName,title,WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
        CW_USEDEFAULT,CW_USEDEFAULT,rect.right-rect.left,rect.bottom-rect.top,0,0,app,0);
    if (!w) ExitProcess(1);
    ShowWindow(w,SW_SHOWNORMAL);
    while (GetMessageA(&msg,0,0,0)>0) {
        if (!IsDialogMessageA(w,&msg)) { TranslateMessage(&msg); DispatchMessageA(&msg); }
    }
    ExitProcess(0);
}

