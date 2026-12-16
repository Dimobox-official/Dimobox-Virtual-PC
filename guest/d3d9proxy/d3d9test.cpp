// d3d9test: проверка d3d9.dll Dimobox в госте (без CRT). Загружает d3d9.dll из своей папки (или системную),
// рисует: треугольник (FFP, Draw*UP), квадрат с пиксельным шейдером 2.0, квадрат с текстурой (буфер вершин + индексов),
// читает пиксели через GetRenderTargetData и пишет отчёт в C:\d3d9test.txt. FPS — 10 секунд в окне.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d9.h>

#include <intrin.h>

extern "C" int _fltused = 0;

#pragma function(memset)
#pragma function(memcpy)

extern "C" void* __cdecl memset(void* d, int v, size_t n)
{
    __stosb((unsigned char*)d, (unsigned char)v, n);
    return d;
}

extern "C" void* __cdecl memcpy(void* d, const void* s, size_t n)
{
    __movsb((unsigned char*)d, (const unsigned char*)s, n);
    return d;
}

static HANDLE out;

static void Log(const char* fmt, ...)
{
    char text[512];
    va_list a;
    DWORD n;

    va_start(a, fmt);
    wvsprintfA(text, fmt, a);
    va_end(a);
    lstrcatA(text, "\r\n");
    WriteFile(out, text, lstrlenA(text), &n, NULL);
    FlushFileBuffers(out);
}

// итог на экран (видно и на телефоне без открытия журнала); ключ /q — без окна (автоматические прогоны)
static bool quiet;

static void Show(const char* text, bool error)
{
    Log("%s", text);

    if (!quiet)
    {
        MessageBoxA(NULL, text, "d3d9test (Dimobox GPU)", MB_OK | MB_TOPMOST | MB_SETFOREGROUND | (error ? MB_ICONERROR : MB_ICONINFORMATION));
    }
}

struct Vtx { float x, y, z, rhw; DWORD color; };
struct TVtx { float x, y, z, rhw; float u, v; };

static DWORD PixelAt(IDirect3DDevice9* dev, int x, int y)
{
    IDirect3DSurface9* rt = NULL;
    IDirect3DSurface9* mem = NULL;
    D3DSURFACE_DESC d;
    DWORD result = 0xDEADBEEF;

    dev->GetRenderTarget(0, &rt);
    rt->GetDesc(&d);

    HRESULT hr = dev->CreateOffscreenPlainSurface(d.Width, d.Height, d.Format, D3DPOOL_SYSTEMMEM, &mem, NULL);

    if (FAILED(hr))
    {
        Log("CreateOffscreenPlainSurface: %08lX", hr);
    }
    else
    {
        D3DLOCKED_RECT l;

        if (FAILED(hr = dev->GetRenderTargetData(rt, mem)))
        {
            Log("GetRenderTargetData: %08lX", hr);
        }
        else if (SUCCEEDED(hr = mem->LockRect(&l, NULL, D3DLOCK_READONLY)))
        {
            result = *(DWORD*)((BYTE*)l.pBits + y * l.Pitch + x * 4) & 0xFFFFFF;
            mem->UnlockRect();
        }
        else
        {
            Log("LockRect: %08lX", hr);
        }

        mem->Release();
    }

    rt->Release();
    return result;
}

static LRESULT CALLBACK Proc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    return DefWindowProcA(h, m, w, l);
}

typedef IDirect3D9* (WINAPI* CreateFn)(UINT);

static const Vtx tri[3] =
{
    { 160, 20, 0.5f, 1, 0xFFFF0000 },
    { 300, 220, 0.5f, 1, 0xFF00FF00 },
    { 20, 220, 0.5f, 1, 0xFF0000FF },
};

static const Vtx quad[4] =
{
    { 0, 0, 0.5f, 1, 0xFFFFFFFF }, { 40, 0, 0.5f, 1, 0xFFFFFFFF },
    { 0, 40, 0.5f, 1, 0xFFFFFFFF }, { 40, 40, 0.5f, 1, 0xFFFFFFFF },
};

// ps_2_0: mov oC0, c0
static const DWORD psCode[] = { 0xFFFF0200, 0x02000001, 0x800F0800, 0xA0E40000, 0x0000FFFF };

static void Frame(IDirect3DDevice9* dev, IDirect3DPixelShader9* ps, IDirect3DTexture9* tex, IDirect3DVertexBuffer9* vb,
    IDirect3DIndexBuffer9* ib)
{
    dev->Clear(0, NULL, D3DCLEAR_TARGET, 0xFF202040, 1.0f, 0);
    dev->BeginScene();
    dev->SetRenderState(D3DRS_LIGHTING, FALSE);
    dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);

    dev->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
    dev->SetTexture(0, NULL);
    dev->SetPixelShader(NULL);
    dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 1, tri, sizeof(Vtx));

    if (ps)
    {
        const float c[4] = { 1, 1, 0, 1 };
        dev->SetPixelShader(ps);
        dev->SetPixelShaderConstantF(0, c, 1);
        dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, quad, sizeof(Vtx));
        dev->SetPixelShader(NULL);
    }

    if (tex && vb && ib)
    {
        dev->SetFVF(D3DFVF_XYZRHW | D3DFVF_TEX1);
        dev->SetTexture(0, tex);
        dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
        dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
        dev->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
        dev->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
        dev->SetStreamSource(0, vb, 0, sizeof(TVtx));
        dev->SetIndices(ib);
        dev->DrawIndexedPrimitive(D3DPT_TRIANGLELIST, 0, 0, 4, 0, 2);
        dev->SetTexture(0, NULL);
        dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_MODULATE);
    }

    dev->EndScene();
}

extern "C" void WinMainCRTStartup()
{
    out = CreateFileA("C:\\d3d9test.txt", GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);

    for (const char* p = GetCommandLineA(); *p; p++)
    {
        if ((p[0] == '/' || p[0] == '-') && (p[1] == 'q' || p[1] == 'Q'))
        {
            quiet = true;
        }
    }

    char path[MAX_PATH];
    GetModuleFileNameA(NULL, path, MAX_PATH);

    for (int i = lstrlenA(path); i > 0; i--)
    {
        if (path[i - 1] == '\\')
        {
            path[i] = 0;
            break;
        }
    }

    lstrcatA(path, "d3d9.dll");

    HMODULE lib = LoadLibraryA(path);

    if (!lib)
    {
        lib = LoadLibraryA("d3d9.dll");
    }

    GetModuleFileNameA(lib, path, MAX_PATH);
    Log("d3d9: %s", path);

    CreateFn create = lib ? (CreateFn)GetProcAddress(lib, "Direct3DCreate9") : NULL;
    IDirect3D9* d3d = create ? create(D3D_SDK_VERSION) : NULL;

    if (!d3d)
    {
        Show(lib ? "Direct3DCreate9: FAILED (d3d9.dll loaded, no device)" : "Direct3DCreate9: FAILED (d3d9.dll not found)", true);
        ExitProcess(1);
    }

    D3DADAPTER_IDENTIFIER9 id;
    d3d->GetAdapterIdentifier(0, 0, &id);
    Log("adapter: %s (%s) %04lX:%04lX", id.Description, id.Driver, id.VendorId, id.DeviceId);

    D3DCAPS9 caps;
    HRESULT hr = d3d->GetDeviceCaps(0, D3DDEVTYPE_HAL, &caps);
    Log("caps: %08lX VS %lX PS %lX", hr, caps.VertexShaderVersion & 0xFFFF, caps.PixelShaderVersion & 0xFFFF);

    WNDCLASSA wc;
    ZeroMemory(&wc, sizeof(wc));
    wc.lpfnWndProc = Proc;
    wc.hInstance = GetModuleHandleA(NULL);
    wc.lpszClassName = "d3d9test";
    RegisterClassA(&wc);

    HWND wnd = CreateWindowA("d3d9test", "d3d9test", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 40, 40, 340, 280, NULL, NULL, wc.hInstance, NULL);
    RECT r = { 0, 0, 320, 240 };
    AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
    SetWindowPos(wnd, NULL, 0, 0, r.right - r.left, r.bottom - r.top, SWP_NOMOVE | SWP_NOZORDER);

    D3DPRESENT_PARAMETERS pp;
    ZeroMemory(&pp, sizeof(pp));
    pp.Windowed = TRUE;
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    pp.BackBufferFormat = D3DFMT_X8R8G8B8;
    pp.BackBufferWidth = 320;
    pp.BackBufferHeight = 240;
    pp.hDeviceWindow = wnd;
    pp.EnableAutoDepthStencil = TRUE;
    pp.AutoDepthStencilFormat = D3DFMT_D24S8;
    pp.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;

    IDirect3DDevice9* dev = NULL;
    hr = d3d->CreateDevice(0, D3DDEVTYPE_HAL, wnd, D3DCREATE_HARDWARE_VERTEXPROCESSING, &pp, &dev);
    Log("CreateDevice: %08lX", hr);

    if (FAILED(hr))
    {
        char text[256];
        wsprintfA(text, "CreateDevice FAILED: %08lX\r\nadapter: %s\r\n\r\nIs the Dimobox GPU driver installed (vga=dimobox)?", hr, id.Description);
        Show(text, true);
        ExitProcess(2);
    }

    IDirect3DPixelShader9* ps = NULL;
    hr = dev->CreatePixelShader(psCode, &ps);
    Log("CreatePixelShader: %08lX", hr);

    // текстура 2x2: зелёная слева, пурпурная справа
    IDirect3DTexture9* tex = NULL;
    hr = dev->CreateTexture(2, 2, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &tex, NULL);
    Log("CreateTexture: %08lX", hr);

    if (tex)
    {
        D3DLOCKED_RECT l;

        if (SUCCEEDED(tex->LockRect(0, &l, NULL, 0)))
        {
            for (int y = 0; y < 2; y++)
            {
                DWORD* row = (DWORD*)((BYTE*)l.pBits + y * l.Pitch);
                row[0] = 0xFF00FF00;
                row[1] = 0xFFFF00FF;
            }

            tex->UnlockRect(0);
        }
    }

    // квадрат 240..320 x 160..240 через буфер вершин и индексов
    IDirect3DVertexBuffer9* vb = NULL;
    IDirect3DIndexBuffer9* ib = NULL;
    dev->CreateVertexBuffer(4 * sizeof(TVtx), D3DUSAGE_WRITEONLY, D3DFVF_XYZRHW | D3DFVF_TEX1, D3DPOOL_MANAGED, &vb, NULL);
    dev->CreateIndexBuffer(6 * 2, D3DUSAGE_WRITEONLY, D3DFMT_INDEX16, D3DPOOL_MANAGED, &ib, NULL);

    if (vb && ib)
    {
        TVtx* v;
        WORD* ix;

        vb->Lock(0, 0, (void**)&v, 0);
        TVtx q[4] = { { 240, 160, 0.5f, 1, 0, 0 }, { 320, 160, 0.5f, 1, 1, 0 }, { 240, 240, 0.5f, 1, 0, 1 }, { 320, 240, 0.5f, 1, 1, 1 } };
        CopyMemory(v, q, sizeof(q));
        vb->Unlock();

        ib->Lock(0, 0, (void**)&ix, 0);
        WORD idx[6] = { 0, 1, 2, 2, 1, 3 };
        CopyMemory(ix, idx, sizeof(idx));
        ib->Unlock();
    }

    DWORD start = GetTickCount();
    int frames = 0;

    while (GetTickCount() - start < 10000)
    {
        Frame(dev, ps, tex, vb, ib);

        if (FAILED(hr = dev->Present(NULL, NULL, NULL, NULL)))
        {
            Log("Present: %08lX", hr);
            break;
        }

        frames++;

        MSG msg;

        while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE))
        {
            DispatchMessageA(&msg);
        }
    }

    DWORD elapsed = GetTickCount() - start;
    Log("frames %d in %lu ms", frames, elapsed);

    Frame(dev, ps, tex, vb, ib);

    DWORD a = PixelAt(dev, 160, 150), b = PixelAt(dev, 300, 10), c = PixelAt(dev, 10, 10);
    DWORD t1 = PixelAt(dev, 250, 200), t2 = PixelAt(dev, 310, 200);
    Log("center %06lX (triangle), corner %06lX (clear 202040), shader %06lX (FFFF00)", a, b, c);
    Log("texture %06lX (00FF00), %06lX (FF00FF)", t1, t2);
    bool ok = b == 0x202040 && c == 0xFFFF00 && a != 0x202040 && t1 == 0x00FF00 && t2 == 0xFF00FF;
    Log("%s", ok ? "RESULT OK" : "RESULT WRONG");

    // то же без глубины и без текстуры на стадии 0 (диагностика)
    dev->SetRenderState(D3DRS_ZENABLE, FALSE);
    Frame(dev, ps, tex, vb, ib);
    Log("no z: center %06lX, shader %06lX, texture %06lX", PixelAt(dev, 160, 150), PixelAt(dev, 10, 10), PixelAt(dev, 250, 200));
    dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG2);
    dev->SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
    Frame(dev, NULL, NULL, NULL, NULL);
    Log("no z, diffuse only: center %06lX", PixelAt(dev, 160, 150));

    if (tex) tex->Release();
    if (vb) vb->Release();
    if (ib) ib->Release();
    if (ps) ps->Release();
    dev->Release();
    d3d->Release();
    Log("released");

    // итог окном: результат проверки пикселей и кадры в секунду
    char text[256];
    wsprintfA(text, "%s\r\n%d frames in %lu ms = %lu FPS\r\n\r\nlog: C:\\d3d9test.txt", ok ? "RESULT OK" : "RESULT WRONG", frames, elapsed,
        elapsed ? (DWORD)((frames * 1000u) / elapsed) : 0);
    Show(text, !ok);
    CloseHandle(out);
    Sleep(quiet ? 1500 : 0);
    ExitProcess(0);
}
