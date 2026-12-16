// icdsel: выбор ICD OpenGL в Win98 (ключ OpenGLdrivers, значение по умолчанию).
//   ICDSEL.EXE q          — записать текущее значение по умолчанию в C:\ICD.TXT
//   ICDSEL.EXE s VMWSVGA  — установить значение по умолчанию
// Сборка: build_icdsel.cmd (без CRT, Win98+).
#include <windows.h>

// сборка без CRT: компилятор зовёт memset для обнуления локальных массивов
extern "C" void* memset(void* d, int c, size_t n)
{
    unsigned char* p = (unsigned char*)d;
    while (n--) *p++ = (unsigned char)c;
    return d;
}

static void Log(const char* text)
{
    HANDLE f = CreateFileA("C:\\ICD.TXT", GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    DWORD n;
    WriteFile(f, text, lstrlenA(text), &n, nullptr);
    CloseHandle(f);
}

int WINAPI WinMain(HINSTANCE, HINSTANCE, LPSTR cmd, int)
{
    HKEY k;
    char b[512];
    LONG r = RegOpenKeyExA(HKEY_LOCAL_MACHINE, "System\\CurrentControlSet\\Control\\OpenGLdrivers", 0, KEY_READ | KEY_WRITE, &k);
    if (r != ERROR_SUCCESS)
    {
        wsprintfA(b, "open err %ld", r);
        Log(b);
        return 1;
    }

    bool set = cmd[0] == 's' || cmd[0] == 'S';
    if (set)
    {
        const char* v = cmd + 1;
        while (*v == ' ') v++;
        r = RegSetValueExA(k, "", 0, REG_SZ, (const BYTE*)v, lstrlenA(v) + 1);
        wsprintfA(b, "set '%s' err %ld", v, r);
        Log(b);
    }
    else
    {
        char val[256] = "";
        DWORD type = 0, len = sizeof(val) - 1;
        r = RegQueryValueExA(k, "", nullptr, &type, (BYTE*)val, &len);
        wsprintfA(b, "query err %ld type %lu len %lu val '%s'", r, type, len, r == ERROR_SUCCESS ? val : "?");
        Log(b);
    }

    RegCloseKey(k);
    return 0;
}
