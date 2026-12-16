/*
 * dgpu3d.exe — проверка 3D своей видеокарты Dimobox GPU из программы гостя (Windows XP/7, драйвер dimoboxd).
 * Через ExtEscape шлёт карте команды SVGA3D (поверхность 256x256, буфер вершин, очистка, треугольник, PRESENT
 * в угол экрана), проверяет точки экрана GetPixel и крутит треугольник 300 кадров для замера FPS.
 * Итог — в C:\DGPU3D.TXT (и в заголовке окна консоли нет — программа без окна). Без CRT.
 */
#include <windows.h>
#include "..\display\common\dimobox_gpu.h"

#define RT 256
#define AT_X 64
#define AT_Y 64

int _fltused = 0;  /* без CRT: компилятор ссылается на него при работе с float */

static ULONG cmds[4096];
static ULONG ncmd;

static void Put(ULONG v)
{
    cmds[ncmd++] = v;
}

static void Cmd3d(ULONG id, const ULONG* body, ULONG n)
{
    ULONG i;

    Put(DGPU_CMD(DGPU_CMD_3D, n + 2));
    Put(id);

    for (i = 0; i < n; i++)
    {
        Put(body[i]);
    }
}

static ULONG F(float f)
{
    return *(ULONG*)&f;
}

/* синус без CRT: приведение к [-pi, pi] и ряд */
static float Sin(float x)
{
    const float pi = 3.14159265f;
    float x2, r;

    while (x > pi) x -= 2 * pi;
    while (x < -pi) x += 2 * pi;

    x2 = x * x;
    r = x * (1 - x2 / 6 * (1 - x2 / 20 * (1 - x2 / 42 * (1 - x2 / 72))));
    return r;
}

static HDC dc;

static BOOL Submit(ULONG* bad)
{
    *bad = 0;
    return ExtEscape(dc, DGPU_ESC_SUBMIT, (int)(ncmd * 4), (LPCSTR)cmds, sizeof(ULONG), (LPSTR)bad) > 0;
}

/* три вершины POSITIONT + цвет (20 байт) в начало рабочей области */
static BOOL WriteVertices(float angle)
{
    ULONG buf[1 + 15];
    int i;

    buf[0] = 0;

    for (i = 0; i < 3; i++)
    {
        float a = angle + i * 2.0943951f;
        static const ULONG colors[3] = { 0xFFFF0000, 0xFF00FF00, 0xFF0000FF };

        buf[1 + i * 5] = F(RT / 2 + 110 * Sin(a));
        buf[2 + i * 5] = F(RT / 2 - 110 * Sin(a + 1.5707963f));
        buf[3 + i * 5] = F(0.5f);
        buf[4 + i * 5] = F(1.0f);
        buf[5 + i * 5] = colors[i];
    }

    return ExtEscape(dc, DGPU_ESC_WRITE, sizeof(buf), (LPCSTR)buf, 0, NULL) > 0;
}

static void Log(const char* text)
{
    HANDLE f = CreateFileA("C:\\DGPU3D.TXT", GENERIC_WRITE, 0, NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    DWORD written;

    if (f != INVALID_HANDLE_VALUE)
    {
        SetFilePointer(f, 0, NULL, FILE_END);
        WriteFile(f, text, lstrlenA(text), &written, NULL);
        CloseHandle(f);
    }
}

void __cdecl WinMainCRTStartup(void)
{
    DGPU_ESC_INFO info;
    ULONG code = DGPU_ESC_QUERY, bad = 0, scratch, i;
    char text[512];
    COLORREF center, corner, red;
    DWORD t0, t1;
    int ok = 0;

    DeleteFileA("C:\\DGPU3D.TXT");
    dc = GetDC(NULL);

    if (ExtEscape(dc, QUERYESCSUPPORT, sizeof(code), (LPCSTR)&code, 0, NULL) <= 0 ||
        ExtEscape(dc, DGPU_ESC_QUERY, 0, NULL, sizeof(info), (LPSTR)&info) <= 0 || info.magic != DGPU_MAGIC)
    {
        Log("dgpu3d: no Dimobox GPU 3D (driver dimoboxd without escape or other video card)\r\n");
        ExitProcess(1);
    }

    wsprintfA(text, "dgpu3d: caps %lX vram %lu screen %lux%lux%lu scratch %lX+%lX\r\n", info.caps, info.vramSize,
        info.width, info.height, info.bpp, info.scratchOffset, info.scratchSize);
    Log(text);

    if (!(info.caps & DGPU_CAP_3D) || info.scratchSize < 4096 || info.bpp != 32)
    {
        Log("dgpu3d: need 3D caps, scratch area and 32-bit screen\r\n");
        ExitProcess(2);
    }

    scratch = info.scratchOffset;

    /* один раз: поверхности, контекст */
    {
        const ULONG rt[] = { 1, 0, 2, 1, 0, 0, 0, 0, 0, RT, RT, 1 };          /* SURFACE_DEFINE 1: A8R8G8B8 */
        const ULONG vb[] = { 2, 1u << 4, 37, 1, 0, 0, 0, 0, 0, 60, 1, 1 };     /* SURFACE_DEFINE 2: буфер вершин */
        const ULONG ctx[] = { 1 };
        const ULONG target[] = { 1, 2, 1, 0, 0 };
        const ULONG vp[] = { 1, 0, 0, RT, RT };

        ncmd = 0;
        Cmd3d(1040, rt, 12);
        Cmd3d(1040, vb, 12);
        Cmd3d(1045, ctx, 1);
        Cmd3d(1050, target, 5);
        Cmd3d(1055, vp, 5);

        if (!Submit(&bad))
        {
            wsprintfA(text, "dgpu3d: setup rejected, bad word %lu\r\n", bad);
            Log(text);
            ExitProcess(3);
        }
    }

    /* кадр: вершины -> DMA -> очистка -> треугольник -> PRESENT в (AT_X, AT_Y) */
    {
        ULONG frame;
        const ULONG frames = 300;

        t0 = GetTickCount();

        for (frame = 0; frame <= frames; frame++)
        {
            const ULONG clear[] = { 1, 1, 0xFF203040, F(1.0f), 0 };
            const ULONG dma[] = { DGPU_GMR_VRAM, scratch, 60, 2, 0, 0, 1, 0, 0, 0, 60, 1, 1, 0, 0, 0 };
            const ULONG draw[] = { 1, 2, 1,
                3, 0, 9, 0, 2, 0, 20, 0, 0,
                4, 0, 10, 0, 2, 16, 20, 0, 0,
                1, 1, 0xFFFFFFFF, 0, 0, 0, 0 };
            const ULONG present[] = { 1, AT_X, AT_Y, RT, RT, 0, 0 };

            /* первый кадр — без поворота (для проверки точек), дальше крутим */
            if (!WriteVertices(frame == 0 ? 0.0f : (float)(int)frame * 0.05f))
            {
                Log("dgpu3d: write rejected\r\n");
                ExitProcess(4);
            }

            ncmd = 0;
            Cmd3d(1044, dma, 16);
            Cmd3d(1057, clear, 5);
            Cmd3d(1063, draw, 28);
            Cmd3d(1058, present, 7);

            if (!Submit(&bad))
            {
                wsprintfA(text, "dgpu3d: frame rejected, bad word %lu\r\n", bad);
                Log(text);
                ExitProcess(5);
            }

            if (frame == 0)
            {
                /* GDI видит тот же кадр в видеопамяти: центр треугольника цветной, угол — цвет очистки */
                center = GetPixel(dc, AT_X + RT / 2, AT_Y + RT / 2);
                corner = GetPixel(dc, AT_X + 2, AT_Y + 2);
                red = GetPixel(dc, AT_X + RT / 2, AT_Y + RT / 2 - 100);
                ok = corner == RGB(0x20, 0x30, 0x40) && center != corner && (GetRValue(red) > 200 && GetGValue(red) < 60);
                wsprintfA(text, "dgpu3d: first frame center %06lX corner %06lX top %06lX -> %s\r\n", center, corner, red,
                    ok ? "OK" : "FAIL");
                Log(text);
                Sleep(1500);
                t0 = GetTickCount();
            }
        }

        t1 = GetTickCount();
        i = t1 - t0 ? frames * 1000 / (t1 - t0) : 0;
        wsprintfA(text, "dgpu3d: %lu frames in %lu ms, %lu fps\r\n", frames, t1 - t0, i);
        Log(text);
    }

    ReleaseDC(NULL, dc);
    ExitProcess(ok ? 0 : 6);
}
