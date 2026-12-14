// d3dtest: проверка Direct3D 9 внутри гостя (сборка: cl /O2 /MT d3dtest.cpp d3d9.lib user32.lib)
// Рисует треугольник (фиксированный конвейер) и прямоугольник (пиксельный шейдер 2.0), читает пиксели и пишет отчёт
#include <d3d9.h>
#include <stdio.h>

static FILE* out;

#define LOG(...) do { printf(__VA_ARGS__); printf("\n"); if (out) { fprintf(out, __VA_ARGS__); fprintf(out, "\n"); fflush(out); } } while (0)

struct Vtx { float x, y, z, rhw; DWORD color; };

static DWORD PixelAt(IDirect3DDevice9* dev, int x, int y)
{
    IDirect3DSurface9* rt = nullptr;
    IDirect3DSurface9* mem = nullptr;
    D3DSURFACE_DESC d;
    DWORD result = 0xDEADBEEF;

    dev->GetRenderTarget(0, &rt);
    rt->GetDesc(&d);

    HRESULT cr = dev->CreateOffscreenPlainSurface(d.Width, d.Height, d.Format, D3DPOOL_SYSTEMMEM, &mem, nullptr);

    if (FAILED(cr))
    {
        LOG("CreateOffscreenPlainSurface fmt %d: %08lX", (int)d.Format, (unsigned long)cr);
    }
    else
    {
        HRESULT hr = dev->GetRenderTargetData(rt, mem);
        D3DLOCKED_RECT l;

        if (FAILED(hr))
        {
            LOG("GetRenderTargetData: %08lX", (unsigned long)hr);
        }
        else if (SUCCEEDED(hr = mem->LockRect(&l, nullptr, D3DLOCK_READONLY)))
        {
            result = *(DWORD*)((BYTE*)l.pBits + y * l.Pitch + x * 4) & 0xFFFFFF;
            mem->UnlockRect();
        }
        else
        {
            LOG("LockRect: %08lX", (unsigned long)hr);
        }

        mem->Release();
    }

    rt->Release();
    return result;
}

static void Where(const char* what, void* a)
{
    HMODULE mod = nullptr;
    char name[260] = "?";

    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)a, &mod))
    {
        GetModuleFileNameA(mod, name, sizeof(name));
    }

    LOG("%s %p = %s+%llX", what, a, name, (unsigned long long)((BYTE*)a - (BYTE*)mod));
}

// падение драйвера: код, адрес, стек
static LONG WINAPI Crash(EXCEPTION_POINTERS* e)
{
    LOG("CRASH code %08lX flags %lu info %llX %llX", (unsigned long)e->ExceptionRecord->ExceptionCode, (unsigned long)e->ExceptionRecord->ExceptionFlags,
        (unsigned long long)e->ExceptionRecord->ExceptionInformation[0], (unsigned long long)e->ExceptionRecord->ExceptionInformation[1]);
    Where("at", e->ExceptionRecord->ExceptionAddress);

    BYTE* ip = (BYTE*)e->ExceptionRecord->ExceptionAddress;

    if (!IsBadReadPtr(ip, 16))
    {
        LOG("bytes %02X %02X %02X %02X %02X %02X %02X %02X", ip[0], ip[1], ip[2], ip[3], ip[4], ip[5], ip[6], ip[7]);
    }

#ifdef _WIN64
    CONTEXT* c = e->ContextRecord;
    LOG("rax %llX rcx %llX rdx %llX rbx %llX rsp %llX rbp %llX rsi %llX rdi %llX", c->Rax, c->Rcx, c->Rdx, c->Rbx, c->Rsp, c->Rbp, c->Rsi, c->Rdi);
    LOG("r8 %llX r9 %llX r10 %llX r11 %llX r12 %llX r13 %llX r14 %llX r15 %llX", c->R8, c->R9, c->R10, c->R11, c->R12, c->R13, c->R14, c->R15);
    void** sp = (void**)c->Rsp;
#else
    CONTEXT* c = e->ContextRecord;
    LOG("eax %lX ecx %lX edx %lX ebx %lX esp %lX ebp %lX esi %lX edi %lX", c->Eax, c->Ecx, c->Edx, c->Ebx, c->Esp, c->Ebp, c->Esi, c->Edi);
    void** sp = (void**)c->Esp;
#endif
    int shown = 0;

    for (int i = 0; i < 400 && shown < 10 && !IsBadReadPtr(sp + i, sizeof(void*)); i++)
    {
        HMODULE mod = nullptr;

        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)sp[i], &mod) && mod)
        {
            Where("  ret", sp[i]);
            shown++;
        }
    }

    ExitProcess(9);
}

static LRESULT CALLBACK Proc(HWND h, UINT m, WPARAM w, LPARAM l) { return DefWindowProcA(h, m, w, l); }

int main(int argc, char** argv)
{
    fopen_s(&out, argc > 1 ? argv[1] : "C:\\d3dtest.txt", "w");

    IDirect3D9* d3d = Direct3DCreate9(D3D_SDK_VERSION);

    if (!d3d)
    {
        LOG("Direct3DCreate9: FAILED");
        return 1;
    }

    D3DADAPTER_IDENTIFIER9 id = {};
    d3d->GetAdapterIdentifier(0, 0, &id);
    LOG("adapter: %s (%s) %04lX:%04lX", id.Description, id.Driver, (unsigned long)id.VendorId, (unsigned long)id.DeviceId);

    D3DCAPS9 caps = {};
    HRESULT hr = d3d->GetDeviceCaps(0, D3DDEVTYPE_HAL, &caps);
    LOG("caps: %08lX VS %lX PS %lX tex %lux%lu streams %lu devcaps %08lX", (unsigned long)hr, (unsigned long)caps.VertexShaderVersion & 0xFFFF, (unsigned long)caps.PixelShaderVersion & 0xFFFF,
        (unsigned long)caps.MaxTextureWidth, (unsigned long)caps.MaxTextureHeight, (unsigned long)caps.MaxStreams, (unsigned long)caps.DevCaps);

    WNDCLASSA wc = {};
    wc.lpfnWndProc = Proc;
    wc.hInstance = GetModuleHandleA(nullptr);
    wc.lpszClassName = "d3dtest";
    RegisterClassA(&wc);

    HWND wnd = CreateWindowA("d3dtest", "d3dtest", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 40, 40, 340, 280, nullptr, nullptr, wc.hInstance, nullptr);

    D3DPRESENT_PARAMETERS pp = {};
    pp.Windowed = TRUE;
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    pp.BackBufferFormat = D3DFMT_X8R8G8B8;
    pp.BackBufferWidth = 320;
    pp.BackBufferHeight = 240;
    pp.hDeviceWindow = wnd;
    pp.PresentationInterval = (argc > 2) ? D3DPRESENT_INTERVAL_IMMEDIATE : D3DPRESENT_INTERVAL_DEFAULT;

    IDirect3DDevice9* dev = nullptr;
    hr = d3d->CreateDevice(0, D3DDEVTYPE_HAL, wnd, D3DCREATE_HARDWARE_VERTEXPROCESSING, &pp, &dev);
    LOG("CreateDevice HW: %08lX", (unsigned long)hr);

    if (FAILED(hr))
    {
        hr = d3d->CreateDevice(0, D3DDEVTYPE_HAL, wnd, D3DCREATE_SOFTWARE_VERTEXPROCESSING, &pp, &dev);
        LOG("CreateDevice SW: %08lX", (unsigned long)hr);
    }

    if (FAILED(hr))
    {
        return 2;
    }

    const Vtx tri[3] = {
        { 160, 20, 0.5f, 1, 0xFFFF0000 },
        { 300, 220, 0.5f, 1, 0xFF00FF00 },
        { 20, 220, 0.5f, 1, 0xFF0000FF },
    };
    const Vtx quad[4] = {
        { 0, 0, 0.5f, 1, 0xFFFFFFFF }, { 40, 0, 0.5f, 1, 0xFFFFFFFF },
        { 0, 40, 0.5f, 1, 0xFFFFFFFF }, { 40, 40, 0.5f, 1, 0xFFFFFFFF },
    };

    // ps_2_0: mov oC0, c0
    static const DWORD psCode[] = { 0xFFFF0200, 0x02000001, 0x800F0800, 0xA0E40000, 0x0000FFFF };
    IDirect3DPixelShader9* ps = nullptr;
    hr = dev->CreatePixelShader(psCode, &ps);
    LOG("CreatePixelShader: %08lX", (unsigned long)hr);

    DWORD start = GetTickCount();
    int frames = 0;

    for (int i = 0; i < 100000; i++)
    {
        dev->Clear(0, nullptr, D3DCLEAR_TARGET, 0xFF202040, 1.0f, 0);
        dev->BeginScene();
        dev->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
        dev->SetRenderState(D3DRS_LIGHTING, FALSE);
        dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
        dev->SetPixelShader(nullptr);
        dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 1, tri, sizeof(Vtx));

        if (ps)
        {
            const float c[4] = { 1, 1, 0, 1 };
            dev->SetPixelShader(ps);
            dev->SetPixelShaderConstantF(0, c, 1);
            dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, quad, sizeof(Vtx));
        }

        dev->EndScene();

        if (FAILED(hr = dev->Present(nullptr, nullptr, nullptr, nullptr)))
        {
            LOG("Present: %08lX", (unsigned long)hr);
            break;
        }

        frames++;

        MSG msg;

        while (PeekMessageA(&msg, nullptr, 0, 0, PM_REMOVE))
        {
            DispatchMessageA(&msg);
        }

        if (GetTickCount() - start > 30000)
        {
            break;
        }
    }

    DWORD ms = GetTickCount() - start;
    LOG("frames %d in %lu ms", frames, (unsigned long)ms);

    // в кадре после Present содержимое не определено: ещё раз без Present
    dev->Clear(0, nullptr, D3DCLEAR_TARGET, 0xFF202040, 1.0f, 0);
    dev->BeginScene();
    dev->SetPixelShader(nullptr);
    dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 1, tri, sizeof(Vtx));

    if (ps)
    {
        dev->SetPixelShader(ps);
        dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, quad, sizeof(Vtx));
    }

    dev->EndScene();

    DWORD a = PixelAt(dev, 160, 150), b = PixelAt(dev, 300, 10), c = PixelAt(dev, 10, 10);
    LOG("center %06lX (triangle), corner %06lX (clear 202040), shader %06lX (FFFF00)", (unsigned long)a, (unsigned long)b, (unsigned long)c);
    LOG("%s", (b == 0x202040 && c == 0xFFFF00 && a != 0x202040) ? "RESULT OK" : "RESULT WRONG");

    Sleep(3000);
    return 0;
}
