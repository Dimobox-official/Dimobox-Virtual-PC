// glbench: замер FPS OpenGL в госте Win98 (Mesa9x/SoftGPU -> SVGA3D эмулятора).
// Сборка: build_glbench.cmd (cl x86, без CRT, subsystem 4.0 через pe40.py).
// Запуск: GLBENCH.EXE [секунды] [размер сцены 1..3]. Рисует большие текстурированные квады
// (нагрузка на растеризатор хоста) и кубики (геометрия), FPS — в заголовке окна и C:\GLBENCH.TXT.
#include <windows.h>
#include <string.h>
#include <gl/gl.h>

// сборка без CRT: маркер использования float (значения не важны, символ должен существовать)
extern "C" int _fltused = 0x9875;

extern "C" void* memset(void* d, int c, size_t n)
{
    unsigned char* p = (unsigned char*)d;
    while (n--) *p++ = (unsigned char)c;
    return d;
}

static bool HasRun(const char* s)
{
    return s[0] == 'r' && s[1] == 'u' && s[2] == 'n';
}

static HDC dc;
static HGLRC rc;
static HWND mainWin;
static int winW = 640, winH = 480;
static DWORD startTick;
static int runSeconds = 20;
static int sceneSize = 2;
static GLuint tex;
static bool done;
static int finalFps100;          // FPS * 100, целое
static const char* renderer = "?";

static DWORD logErr;
static DWORD logN;

static void Log(const char* text)
{
    HANDLE f = CreateFileA("C:\\GLBENCH.TXT", GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) { logErr = GetLastError(); return; }
    logErr = 0;
    WriteFile(f, text, lstrlenA(text), &logN, nullptr);
    CloseHandle(f);
}

static void Title(int fps100)
{
    char b[160];
    wsprintfA(b, "glbench FPS=%d.%02d %s", fps100 / 100, fps100 % 100, renderer);
    SetWindowTextA(mainWin, b);
}

static void MakeTexture()
{
    unsigned char px[64 * 64 * 3];
    for (int y = 0; y < 64; y++)
        for (int x = 0; x < 64; x++)
        {
            int c = ((x >> 3) ^ (y >> 3)) & 1;
            int i = (y * 64 + x) * 3;
            px[i] = c ? 230 : 40;
            px[i + 1] = c ? 120 : 90;
            px[i + 2] = c ? 60 : 200;
        }
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexImage2D(GL_TEXTURE_2D, 0, 3, 64, 64, 0, GL_RGB, GL_UNSIGNED_BYTE, px);
}

static void Quad(float s)
{
    glBegin(GL_QUADS);
    glTexCoord2f(0, 0); glVertex3f(-s, -s, 0);
    glTexCoord2f(1, 0); glVertex3f(s, -s, 0);
    glTexCoord2f(1, 1); glVertex3f(s, s, 0);
    glTexCoord2f(0, 1); glVertex3f(-s, s, 0);
    glEnd();
}

static void Cube(float s)
{
    glBegin(GL_QUADS);
    glTexCoord2f(0, 0); glVertex3f(-s, -s, s); glTexCoord2f(1, 0); glVertex3f(s, -s, s);
    glTexCoord2f(1, 1); glVertex3f(s, s, s); glTexCoord2f(0, 1); glVertex3f(-s, s, s);
    glTexCoord2f(0, 0); glVertex3f(s, -s, -s); glTexCoord2f(1, 0); glVertex3f(-s, -s, -s);
    glTexCoord2f(1, 1); glVertex3f(-s, s, -s); glTexCoord2f(0, 1); glVertex3f(s, s, -s);
    glTexCoord2f(0, 0); glVertex3f(-s, s, s); glTexCoord2f(1, 0); glVertex3f(s, s, s);
    glTexCoord2f(1, 1); glVertex3f(s, s, -s); glTexCoord2f(0, 1); glVertex3f(-s, s, -s);
    glTexCoord2f(0, 0); glVertex3f(-s, -s, -s); glTexCoord2f(1, 0); glVertex3f(s, -s, -s);
    glTexCoord2f(1, 1); glVertex3f(s, -s, s); glTexCoord2f(0, 1); glVertex3f(-s, -s, s);
    glTexCoord2f(0, 0); glVertex3f(s, -s, s); glTexCoord2f(1, 0); glVertex3f(s, -s, -s);
    glTexCoord2f(1, 1); glVertex3f(s, s, -s); glTexCoord2f(0, 1); glVertex3f(s, s, s);
    glTexCoord2f(0, 0); glVertex3f(-s, -s, -s); glTexCoord2f(1, 0); glVertex3f(-s, -s, s);
    glTexCoord2f(1, 1); glVertex3f(-s, s, s); glTexCoord2f(0, 1); glVertex3f(-s, s, -s);
    glEnd();
}

static void DrawScene(DWORD tick)
{
    float a = (float)((tick / 8) % 360);
    float b = (float)((tick / 13) % 360);

    glClearColor(0.05f, 0.05f, 0.12f, 1);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    glEnable(GL_DEPTH_TEST);
    glEnable(GL_TEXTURE_2D);
    glBindTexture(GL_TEXTURE_2D, tex);

    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    // простая перспектива вручную (без glu): fov ~60 градусов
    float f = 1.73f;
    float zn = 0.5f, zf = 60.0f;
    float m[16] = { f * winH / winW, 0, 0, 0, 0, f, 0, 0, 0, 0, (zf + zn) / (zn - zf), -1, 0, 0, 2 * zf * zn / (zn - zf), 0 };
    glLoadMatrixf(m);

    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();

    // большие квады через весь экран — нагрузка на закраску (растеризатор хоста)
    int quads = 2 + sceneSize * 2;
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glDepthMask(GL_FALSE);
    for (int i = 0; i < quads; i++)
    {
        glLoadIdentity();
        // сдвиг по z: квады на разной глубине, вращение вокруг центра экрана
        float z = -3.0f - (float)i * 1.5f;
        float ang = a + (float)(i * 37);
        float cx = (float)((i % 3) - 1) * 0.8f;
        float cy = (float)((i / 3) - 1) * 0.5f;
        // translate вручную через умножение матрицы
        glTranslatef(cx, cy, z);
        glRotatef(ang, 0, 0, 1);
        glRotatef(b * 0.3f, 1, 0, 0);
        glColor4f(1, 1, 1, 0.55f);
        Quad(2.6f);
    }
    glDepthMask(GL_TRUE);
    glDisable(GL_BLEND);

    // кубики 3x3x3 (или больше при sceneSize 3) — геометрия
    int n = sceneSize >= 3 ? 4 : 3;
    float step = 1.4f;
    for (int x = 0; x < n; x++)
        for (int y = 0; y < n; y++)
            for (int z = 0; z < n; z++)
            {
                glLoadIdentity();
                glTranslatef((float)(x - n / 2) * step, (float)(y - n / 2) * step, -12.0f - (float)z * step);
                glRotatef(a + (float)(x * 30 + y * 60), 1, 1, 0);
                glColor3f(1, 1, 1);
                Cube(0.45f);
            }
}

static LRESULT WINAPI WndProc(HWND w, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == WM_DESTROY) { PostQuitMessage(0); return 0; }
    return DefWindowProcA(w, msg, wp, lp);
}

int WINAPI WinMain(HINSTANCE inst, HINSTANCE, LPSTR cmd, int)
{
    // аргументы: секунды и размер сцены
    {
        int v[2] = { 0, 0 }, k = 0;
        for (const char* p = cmd; *p && k < 2; p++)
        {
            if (*p >= '0' && *p <= '9') { v[k] = v[k] * 10 + (*p - '0'); }
            else if (v[k]) k++;
        }
        if (v[0] >= 3 && v[0] <= 600) runSeconds = v[0];
        if (v[1] >= 1 && v[1] <= 3) sceneSize = v[1];
    }

    // ICD OpenGL (SVGA3D) выбирается реестром при загрузке opengl32.dll — она грузится раньше WinMain.
    // Поэтому родительский процесс ставит значение и перезапускает себя с пометкой "run".
    if (!HasRun(cmd))
    {
        // advapi32 грузим динамически: статический импорт в PE Win98 не принимает
        typedef LONG (WINAPI *FnCreate)(HKEY, const char*, DWORD, const char*, DWORD, REGSAM, void*, HKEY*, DWORD*);
        typedef LONG (WINAPI *FnSet)(HKEY, const char*, DWORD, DWORD, const BYTE*, DWORD);
        typedef LONG (WINAPI *FnClose)(HKEY);
        HMODULE adv = LoadLibraryA("advapi32.dll");
        FnCreate pCreate = adv ? (FnCreate)GetProcAddress(adv, "RegCreateKeyExA") : nullptr;
        FnSet pSet = adv ? (FnSet)GetProcAddress(adv, "RegSetValueExA") : nullptr;
        FnClose pClose = adv ? (FnClose)GetProcAddress(adv, "RegCloseKey") : nullptr;
        HKEY k;
        DWORD disp = 0;
        LONG r = pCreate ? pCreate(HKEY_LOCAL_MACHINE, "Software\\Microsoft\\Windows\\CurrentVersion\\OpenGLDrivers",
            0, nullptr, 0, KEY_WRITE, nullptr, &k, &disp) : -1;
        LONG r2 = -1, r3 = -1;
        if (r == ERROR_SUCCESS)
        {
            // Win9x opengl32: значение по умолчанию — имя ICD, запись с этим именем — путь к dll
            r2 = pSet(k, "", 0, REG_SZ, (const BYTE*)"VMWSVGA", 8);
            r3 = pSet(k, "VMWSVGA", 0, REG_SZ, (const BYTE*)"vmwsgl32.dll", 13);
            pClose(k);
        }
        STARTUPINFOA si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        char cl[80];
        wsprintfA(cl, "C:\\GLBENCH.EXE run %d %d", runSeconds, sceneSize);
        BOOL ok = CreateProcessA(nullptr, cl, nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi);
        DWORD le = GetLastError();
        char b[160];
        wsprintfA(b, "parent reg=%ld disp=%lu set=%ld/%ld spawn=%d err=%lu", r, disp, r2, r3, (int)ok, le);
        HANDLE f = CreateFileA("C:\\GLBENCH.REG", GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
        if (f != INVALID_HANDLE_VALUE)
        {
            DWORD n;
            WriteFile(f, b, lstrlenA(b), &n, nullptr);
            CloseHandle(f);
        }
        if (ok)
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            return 0;
        }
    }

    WNDCLASSA wc{};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.lpszClassName = "glbench";
    RegisterClassA(&wc);

    HWND w = CreateWindowA("glbench", "glbench", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
        40, 40, winW + 16, winH + 39, nullptr, nullptr, inst, nullptr);
    if (!w) { Log("no window"); return 1; }
    mainWin = w;
    dc = GetDC(w);

    PIXELFORMATDESCRIPTOR pfd{};
    pfd.nSize = sizeof(pfd);
    pfd.nVersion = 1;
    pfd.dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER;
    pfd.iPixelType = PFD_TYPE_RGBA;
    pfd.cColorBits = 32;
    pfd.cDepthBits = 24;
    int pf = ChoosePixelFormat(dc, &pfd);
    if (!pf || !SetPixelFormat(dc, pf, &pfd)) { Log("no pixel format"); return 1; }
    rc = wglCreateContext(dc);
    if (!rc || !wglMakeCurrent(dc, rc)) { Log("no GL context"); return 1; }

    renderer = (const char*)glGetString(GL_RENDERER);
    if (!renderer) renderer = "?";
    // первый кадр может рисоваться долго (софт в госте): renderer виден сразу — в заголовке и файле
    {
        char b[256];
        wsprintfA(b, "glbench [%s]", renderer);
        SetWindowTextA(mainWin, b);
        wsprintfA(b, "start mode=%s renderer=%s\r\nversion=%s\r\n", HasRun(cmd) ? "child" : "parent",
            renderer, (const char*)glGetString(GL_VERSION));
        Log(b);
    }
    // пауза: пока гость занят, Win98 VCACHE не сбрасывает записи на диск (отчёты и реестр теряются)
    Sleep(20000);
    MakeTexture();
    glViewport(0, 0, winW, winH);

    startTick = GetTickCount();
    DWORD lastReport = startTick;
    int frames = 0, lastFrames = 0;
    MSG msg;

    for (;;)
    {
        while (PeekMessageA(&msg, nullptr, 0, 0, PM_REMOVE))
        {
            if (msg.message == WM_QUIT) goto end;
            TranslateMessage(&msg);
            DispatchMessageA(&msg);
        }

        DWORD now = GetTickCount();

        // после замера гость простаивает: VCACHE сбрасывает отчёт на диск, кадр остаётся на экране;
        // затем чистое выключение — реестр и файлы долетают до диска, следующий старт без scandisk
        if (done)
        {
            if (now - startTick >= (DWORD)runSeconds * 1000 + 15000)
            {
                typedef BOOL (WINAPI *FnExit)(DWORD, DWORD);
                HMODULE u = GetModuleHandleA("user32.dll");
                FnExit pExit = u ? (FnExit)GetProcAddress(u, "ExitWindows") : nullptr;
                if (pExit) pExit(0, 0);
            }
            Sleep(200);
            continue;
        }

        DrawScene(now - startTick);
        SwapBuffers(dc);
        frames++;

        if (now - lastReport >= 1000)
        {
            int fps100 = (int)((frames - lastFrames) * 100000 / (now - lastReport));
            lastReport = now;
            lastFrames = frames;
            Title(fps100);
        }

        if (!done && now - startTick >= (DWORD)runSeconds * 1000)
        {
            done = true;
            finalFps100 = (int)(frames * 100000 / (now - startTick));
            char b[256];
            wsprintfA(b, "FPS=%d.%02d frames=%d ms=%u sec=%d scene=%d\r\nrenderer=%s\r\nversion=%s\r\n",
                finalFps100 / 100, finalFps100 % 100, frames, (unsigned)(now - startTick),
                runSeconds, sceneSize, renderer, (const char*)glGetString(GL_VERSION));
            Log(b);
            Title(finalFps100);
        }
    }

end:
    wglMakeCurrent(nullptr, nullptr);
    wglDeleteContext(rc);
    return 0;
}
