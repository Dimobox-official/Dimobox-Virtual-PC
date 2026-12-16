/*
 * d3d9.dll Dimobox: Direct3D 9 поверх своей видеокарты Dimobox GPU (Windows XP/7 x86, драйвер экрана dimoboxd).
 * Кладётся рядом с игрой (или в system32 вместо системной). Команды D3D9 переводятся в команды SVGA3D (VGPU9)
 * и уходят карте через ExtEscape (DGPU_ESC_WRITE / SUBMIT / READ). Без карты — вызовы идут в системную d3d9.dll.
 *
 * Сделано: устройство (окно и полный экран), буферы вершин и индексов, текстуры 2D и кубические, цели рисования,
 * глубина, фиксированный конвейер (матрицы, стадии текстур, смешивание, трафарет), шейдеры VS/PS 1.x–3.0,
 * описания вершин и FVF, Draw*UP, блоки состояний, запросы, чтение кадра (GetRenderTargetData).
 * Не сделано: освещение FFP (рендер карты его не считает), объёмные текстуры, несколько целей, мультисэмплинг,
 * ProcessVertices, патчи. Журнал: C:\DIMOD3D9.TXT (первые 400 строк), если файл C:\DIMOD3D9.LOG существует — всё.
 * Без CRT (как DimoboxTools): x86, /NODEFAULTLIB, свои new/delete/memset/memcpy.
 */
#define WIN32_LEAN_AND_MEAN
#define D3D_DEBUG_INFO_OFF
#include <windows.h>
#include <initguid.h>
#include <d3d9.h>
#include <intrin.h>
#include "..\display\common\dimobox_gpu.h"

// ============================================================
// без CRT
// ============================================================

extern "C" int _fltused = 0;

// счётчики вызовов для отладки игр (раз в 1024 кадра — в журнал вместе с present)
enum
{
    StUpdateSurface, StUpdateTexture, StStretchRect, StColorFill, StGetRtData, StLockDefault, StLockManaged, StLockSystem,
    StSrgbWrite, StSrgbTexture, StSetTarget, StClipPlane, StDrawNoIb, StDrawNoDecl, StDrawNoStream, StDrawUp, StQuery, StCount
};
static const char* const statNames[StCount] =
{
    "UpdateSurface", "UpdateTexture", "StretchRect", "ColorFill", "GetRTData", "LockDefault", "LockManaged", "LockSystem",
    "SrgbWrite", "SrgbTex", "SetRT", "ClipPlane", "DrawNoIb", "DrawNoDecl", "DrawNoStream", "DrawUp", "Query"
};
static ULONG stats[StCount];

extern "C" int __cdecl _purecall(void)
{
    return 0;
}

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

static void* Alloc(size_t n)
{
    return HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, n ? n : 1);
}

static void Free(void* p)
{
    if (p)
    {
        HeapFree(GetProcessHeap(), 0, p);
    }
}

void* __cdecl operator new(size_t n) { return Alloc(n); }
void* __cdecl operator new[](size_t n) { return Alloc(n); }
void __cdecl operator delete(void* p) { Free(p); }
void __cdecl operator delete[](void* p) { Free(p); }
void __cdecl operator delete(void* p, size_t) { Free(p); }
void __cdecl operator delete[](void* p, size_t) { Free(p); }

// без uuid.lib
extern "C" const GUID IID_IUnknown = { 0x00000000, 0x0000, 0x0000, { 0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46 } };

static bool GuidEq(REFGUID a, REFGUID b)
{
    const ULONG* x = (const ULONG*)&a;
    const ULONG* y = (const ULONG*)&b;
    return x[0] == y[0] && x[1] == y[1] && x[2] == y[2] && x[3] == y[3];
}

static ULONG F2U(float f)
{
    return *(ULONG*)&f;
}

static float U2F(ULONG u)
{
    return *(float*)&u;
}

// ============================================================
// журнал
// ============================================================

static int logLines;
static bool logAll;

// копия строки журнала в эмулятор (команда карты 1999 -> trace.txt хоста): видно, даже если гость завис
static void (*hostLog)(const char* text);

static void Log(const char* fmt, ...)
{
    if (logLines > 400 && !logAll)
    {
        return;
    }

    if (logLines == 0)
    {
        logAll = GetFileAttributesA("C:\\DIMOD3D9.LOG") != INVALID_FILE_ATTRIBUTES;
        DeleteFileA("C:\\DIMOD3D9.TXT");
    }

    logLines++;

    char text[1100];
    va_list args;

    va_start(args, fmt);
    wvsprintfA(text, fmt, args);
    va_end(args);

    if (hostLog)
    {
        hostLog(text);
    }

    lstrcatA(text, "\r\n");

    HANDLE f = CreateFileA(logAll ? "C:\\DIMOD3D9.LOG" : "C:\\DIMOD3D9.TXT", GENERIC_WRITE, FILE_SHARE_READ, NULL, OPEN_ALWAYS,
        FILE_ATTRIBUTE_NORMAL, NULL);

    if (f != INVALID_HANDLE_VALUE)
    {
        DWORD written;
        SetFilePointer(f, 0, NULL, FILE_END);
        WriteFile(f, text, lstrlenA(text), &written, NULL);
        CloseHandle(f);
    }
}

// ============================================================
// связь с картой: ExtEscape на DC экрана
// ============================================================

namespace Gpu
{
    static HDC dc;
    static DGPU_ESC_INFO info;
    static bool ready;
    static CRITICAL_SECTION lock;

    static const ULONG CmdCap = 12000;     // слов в пачке (кольцо 64 КБ)
    static ULONG cmd[CmdCap];
    static ULONG n;
    static ULONG scratchUsed;
    static BYTE* staging;                  // смещение + данные для DGPU_ESC_WRITE
    static const ULONG StagingCap = 1u << 20;
    static ULONG nextSid = 0x1000, nextCid = 1, nextShader = 1;
    static ULONG submits, rejects;
    static bool inFlush;

    static void HostText(const char* text);

    static bool Init()
    {
        if (ready)
        {
            return true;
        }

        InitializeCriticalSection(&lock);
        dc = CreateDCA("DISPLAY", NULL, NULL, NULL);

        ULONG code = DGPU_ESC_QUERY;

        if (!dc || ExtEscape(dc, QUERYESCSUPPORT, sizeof(code), (LPCSTR)&code, 0, NULL) <= 0 ||
            ExtEscape(dc, DGPU_ESC_QUERY, 0, NULL, sizeof(info), (LPSTR)&info) <= 0 || info.magic != DGPU_MAGIC ||
            !(info.caps & DGPU_CAP_3D) || info.scratchSize < (2u << 20))
        {
            Log("gpu: no Dimobox GPU 3D (caps %lX scratch %lX)", info.caps, info.scratchSize);
            return false;
        }

        staging = (BYTE*)Alloc(StagingCap + 16);
        ready = staging != NULL;
        hostLog = ready ? HostText : NULL;
        Log("gpu: caps %lX vram %lu screen %lux%lux%lu scratch %lX+%lX", info.caps, info.vramSize, info.width, info.height,
            info.bpp, info.scratchOffset, info.scratchSize);
        return ready;
    }

    // все накопленные команды — карте (выполняются сразу), рабочая область снова свободна
    static void Flush()
    {
        if (n)
        {
            ULONG bad = 0;

            inFlush = true;

            if (ExtEscape(dc, DGPU_ESC_SUBMIT, (int)(n * 4), (LPCSTR)cmd, sizeof(bad), (LPSTR)&bad) <= 0)
            {
                rejects++;

                if (rejects < 20)
                {
                    Log("gpu: submit of %lu words rejected at word %lu (op %lX id %lu)", n, bad, bad ? cmd[bad - 1] : 0,
                        bad > 1 ? cmd[bad - 1] : 0);
                }
            }

            submits++;
            n = 0;
            inFlush = false;
        }

        scratchUsed = 0;
    }

    // место под words слов команд и bytes байт в рабочей области (с запасом проверки драйвера): иначе Flush
    static void Ensure(ULONG words, ULONG bytes)
    {
        if (n + words > CmdCap || scratchUsed + bytes > info.scratchSize)
        {
            Flush();
        }
    }

    static ULONG* Begin3d(ULONG id, ULONG words)
    {
        Ensure(words + 2, 0);

        ULONG* p = cmd + n;

        p[0] = DGPU_CMD(DGPU_CMD_3D, words + 2);
        p[1] = id;
        n += words + 2;
        return p + 2;
    }

    static void Cmd3d(ULONG id, const ULONG* body, ULONG words)
    {
        ULONG* p = Begin3d(id, words);

        for (ULONG i = 0; i < words; i++)
        {
            p[i] = body[i];
        }
    }

    // строка журнала хосту (команда 1999, до 480 байт, с нулём в конце)
    static void HostText(const char* text)
    {
        if (inFlush || !ready)
        {
            return;
        }

        ULONG len = (ULONG)lstrlenA(text);

        if (len > 1000)
        {
            len = 1000;
        }

        ULONG words = (len + 4) / 4;
        ULONG* p = Begin3d(1999, words);

        memset(p, 0, words * 4);
        memcpy(p, text, len);
    }

    // байты в рабочую область (место уже проверено Ensure): смещение от начала видеопамяти для SURFACE_DMA
    static ULONG Write(const void* data, ULONG bytes)
    {
        ULONG at = scratchUsed;
        ULONG done = 0;

        while (done < bytes)
        {
            ULONG part = bytes - done < StagingCap ? bytes - done : StagingCap;

            *(ULONG*)staging = at + done;
            memcpy(staging + 4, (const BYTE*)data + done, part);
            ExtEscape(dc, DGPU_ESC_WRITE, (int)(part + 4), (LPCSTR)staging, 0, NULL);
            done += part;
        }

        scratchUsed += (bytes + 63) & ~63u;
        return info.scratchOffset + at;
    }

    // DMA в поверхность: прямоугольник x,y w*h (точки; для DXT — точки, шаг — байт на строку блоков)
    static void Dma(ULONG vram, ULONG pitch, ULONG sid, ULONG face, ULONG mip, ULONG dir, ULONG x, ULONG y, ULONG w, ULONG h)
    {
        ULONG* b = Begin3d(1044, 16);

        b[0] = DGPU_GMR_VRAM;
        b[1] = vram;
        b[2] = pitch;
        b[3] = sid;
        b[4] = face;
        b[5] = mip;
        b[6] = dir;
        b[7] = x;
        b[8] = y;
        b[9] = 0;
        b[10] = w;
        b[11] = h;
        b[12] = 1;
        b[13] = 0;
        b[14] = 0;
        b[15] = 0;
    }

    // буфер (вершины, индексы): кусками по 16 КБ (предел ширины DMA у драйвера)
    static void UploadBuffer(ULONG sid, ULONG offset, const void* data, ULONG bytes)
    {
        const ULONG Chunk = 16384;

        while (bytes)
        {
            ULONG part = bytes < 512 * 1024 ? bytes : 512 * 1024;
            ULONG pieces = (part + Chunk - 1) / Chunk;

            Ensure(pieces * 18, part + Chunk * 16 + 64);

            ULONG at = Write(data, part);

            for (ULONG k = 0; k < pieces; k++)
            {
                ULONG w = part - k * Chunk < Chunk ? part - k * Chunk : Chunk;
                Dma(at + k * Chunk, w, sid, 0, 0, 1, offset + k * Chunk, 0, w, 1);
            }

            data = (const BYTE*)data + part;
            offset += part;
            bytes -= part;
        }
    }

    // картинка (уровень текстуры): строки rows (для DXT — строки блоков), шаг pitch
    // (dx, dy) — куда в поверхности (точки; для DXT кратно 4)
    static void UploadImage(ULONG sid, ULONG face, ULONG mip, const BYTE* src, ULONG pitch, ULONG width, ULONG height, bool dxt,
        ULONG dx = 0, ULONG dy = 0)
    {
        ULONG rows = dxt ? (height + 3) / 4 : height;
        ULONG row = 0;

        if (!width || !height || !pitch)
        {
            return;
        }

        while (row < rows)
        {
            ULONG per = (2u << 20) / pitch;

            if (per == 0)
            {
                per = 1;
            }

            if (per > rows - row)
            {
                per = rows - row;
            }

            if (dxt && per * 4 > 16384)
            {
                per = 4096;
            }
            else if (!dxt && per > 16384)
            {
                per = 16384;
            }

            ULONG bytes = per * pitch;

            Ensure(18, bytes + width * 16 + 64);

            ULONG at = Write(src + row * pitch, bytes);
            ULONG y = dxt ? row * 4 : row;
            ULONG h = dxt ? per * 4 : per;

            if (y + h > height)
            {
                h = height - y;
            }

            Dma(at, pitch, sid, face, mip, 1, dx, dy + y, width, h);
            row += per;
        }
    }

    // поверхность -> память программы (через рабочую область и DGPU_ESC_READ)
    static bool Download(ULONG sid, ULONG face, ULONG mip, BYTE* dst, ULONG pitch, ULONG width, ULONG height, bool dxt)
    {
        ULONG rows = dxt ? (height + 3) / 4 : height;
        ULONG bytes = rows * pitch;

        if (bytes + width * 16 + 64 > info.scratchSize)
        {
            return false;
        }

        Flush();

        ULONG at = info.scratchOffset;

        scratchUsed = (bytes + 63) & ~63u;
        Dma(at, pitch, sid, face, mip, 2, 0, 0, width, height);
        Flush();

        ULONG done = 0;

        while (done < bytes)
        {
            ULONG part = bytes - done < StagingCap ? bytes - done : StagingCap;
            ULONG req[2] = { done, part };

            if (ExtEscape(dc, DGPU_ESC_READ, sizeof(req), (LPCSTR)req, (int)part, (LPSTR)(dst + done)) <= 0)
            {
                return false;
            }

            done += part;
        }

        return true;
    }

    static ULONG NewSid() { return nextSid++; }
    static ULONG NewCid() { return nextCid++; }
    static ULONG NewShader() { return nextShader++; }

    // SURFACE_DEFINE: размеры уровней по граням
    static void Define(ULONG sid, ULONG flags, ULONG format, ULONG faces, ULONG mips, ULONG w, ULONG h)
    {
        ULONG* b = Begin3d(1040, 9 + faces * mips * 3);

        b[0] = sid;
        b[1] = flags;
        b[2] = format;

        for (ULONG f = 0; f < 6; f++)
        {
            b[3 + f] = f < faces ? mips : 0;
        }

        ULONG k = 9;

        for (ULONG f = 0; f < faces; f++)
        {
            for (ULONG m = 0; m < mips; m++)
            {
                ULONG mw = w >> m, mh = h >> m;
                b[k++] = mw ? mw : 1;
                b[k++] = mh ? mh : 1;
                b[k++] = 1;
            }
        }
    }

    static void Destroy(ULONG sid)
    {
        if (ready && sid)
        {
            ULONG b[1] = { sid };
            Cmd3d(1041, b, 1);
        }
    }
}

// ============================================================
// форматы
// ============================================================

static ULONG SvgaFormat(D3DFORMAT f)
{
    switch (f)
    {
    case D3DFMT_X8R8G8B8: return 1;
    case D3DFMT_A8R8G8B8: return 2;
    case D3DFMT_R5G6B5: return 3;
    case D3DFMT_X1R5G5B5: return 4;
    case D3DFMT_A1R5G5B5: return 5;
    case D3DFMT_A4R4G4B4: return 6;
    case D3DFMT_D16: case D3DFMT_D16_LOCKABLE: case D3DFMT_D24S8: case D3DFMT_D24X8: case D3DFMT_D32:
    case D3DFMT_D24X4S4: case D3DFMT_D15S1: case D3DFMT_D24FS8: case D3DFMT_D32F_LOCKABLE:
        return 9;
    case D3DFMT_L8: return 11;
    case D3DFMT_A4L4: return 12;
    case D3DFMT_L16: return 13;
    case D3DFMT_A8L8: return 14;
    case D3DFMT_DXT1: return 15;
    case D3DFMT_DXT2: return 16;
    case D3DFMT_DXT3: return 17;
    case D3DFMT_DXT4: return 18;
    case D3DFMT_DXT5: return 19;
    case D3DFMT_V8U8: return 27;
    case D3DFMT_A2R10G10B10: return 26;
    case D3DFMT_A16B16G16R16F: return 24;
    case D3DFMT_A32B32G32R32F: return 25;
    case D3DFMT_A8: return 32;
    case D3DFMT_R16F: return 33;
    case D3DFMT_R32F: return 34;
    case D3DFMT_G16R16F: return 35;
    case D3DFMT_G32R32F: return 36;
    default: return 0;
    }
}

static bool IsDepth(D3DFORMAT f)
{
    return SvgaFormat(f) == 9;
}

static bool IsDxt(D3DFORMAT f)
{
    return f == D3DFMT_DXT1 || f == D3DFMT_DXT2 || f == D3DFMT_DXT3 || f == D3DFMT_DXT4 || f == D3DFMT_DXT5;
}

static ULONG BytesPerPixel(D3DFORMAT f)
{
    switch (f)
    {
    case D3DFMT_R5G6B5: case D3DFMT_X1R5G5B5: case D3DFMT_A1R5G5B5: case D3DFMT_A4R4G4B4: case D3DFMT_L16:
    case D3DFMT_A8L8: case D3DFMT_V8U8: case D3DFMT_D16: case D3DFMT_D16_LOCKABLE: case D3DFMT_R16F: case D3DFMT_D15S1:
        return 2;
    case D3DFMT_L8: case D3DFMT_A8: case D3DFMT_A4L4:
        return 1;
    case D3DFMT_A16B16G16R16F: case D3DFMT_G32R32F:
        return 8;
    case D3DFMT_A32B32G32R32F:
        return 16;
    default:
        return 4;
    }
}

// шаг строки и число строк (для DXT — блоки 4x4)
static void Layout(D3DFORMAT f, ULONG w, ULONG h, ULONG* pitch, ULONG* rows)
{
    if (IsDxt(f))
    {
        *pitch = ((w + 3) / 4) * (f == D3DFMT_DXT1 ? 8 : 16);
        *rows = (h + 3) / 4;
    }
    else
    {
        *pitch = w * BytesPerPixel(f);
        *rows = h;
    }
}

// ============================================================
// общее для ресурсов
// ============================================================

class Device;

static HRESULT NoPrivate()
{
    return D3DERR_NOTFOUND;
}

#define UNKNOWN_METHODS(Iface) \
    STDMETHOD(QueryInterface)(REFIID riid, void** out) \
    { \
        if (!out) return E_POINTER; \
        if (GuidEq(riid, IID_IUnknown) || GuidEq(riid, IID_##Iface)) { *out = this; AddRef(); return S_OK; } \
        *out = NULL; \
        return E_NOINTERFACE; \
    } \
    STDMETHOD_(ULONG, AddRef)() { return (ULONG)InterlockedIncrement(&refs); } \
    STDMETHOD_(ULONG, Release)() { LONG r = InterlockedDecrement(&refs); if (r == 0) { Destroy(); delete this; } return (ULONG)r; }

#define RESOURCE_METHODS(rtype) \
    STDMETHOD(GetDevice)(IDirect3DDevice9** out); \
    STDMETHOD(SetPrivateData)(REFGUID, CONST void*, DWORD, DWORD) { return D3D_OK; } \
    STDMETHOD(GetPrivateData)(REFGUID, void*, DWORD*) { return NoPrivate(); } \
    STDMETHOD(FreePrivateData)(REFGUID) { return D3D_OK; } \
    STDMETHOD_(DWORD, SetPriority)(DWORD p) { DWORD o = priority; priority = p; return o; } \
    STDMETHOD_(DWORD, GetPriority)() { return priority; } \
    STDMETHOD_(void, PreLoad)() {} \
    STDMETHOD_(D3DRESOURCETYPE, GetType)() { return rtype; }

// ============================================================
// консоль игр Source (tier0.dll): сообщения движка — хосту в trace.txt строками «d3d9: con ...»
// Обработчик ставится поверх движкового (тот вызывается дальше), строки копятся в буфере (их пишут разные потоки)
// и уходят хосту из Present
// ============================================================

typedef int (__cdecl* SpewFn)(int type, const char* msg);
typedef void (__cdecl* SpewSetFn)(SpewFn fn);
typedef SpewFn (__cdecl* SpewGetFn)();

static SpewFn spewOld;
static volatile LONG spewLock;
static char spewBuf[65536], spewOut[65536];
static ULONG spewLen, spewLines;

static int __cdecl SpewHook(int type, const char* msg)
{
    if (msg && spewLines < 20000)
    {
        while (InterlockedExchange(&spewLock, 1))
        {
            Sleep(0);
        }

        ULONG len = (ULONG)lstrlenA(msg);

        if (spewLen + len + 4 < sizeof(spewBuf))
        {
            if (type)
            {
                spewBuf[spewLen++] = (char)('0' + (type & 7));
                spewBuf[spewLen++] = '!';
            }

            memcpy(spewBuf + spewLen, msg, len);
            spewLen += len;
            spewLines++;
        }

        InterlockedExchange(&spewLock, 0);
    }

    return spewOld ? spewOld(type, msg) : 1;
}

// поставить обработчик (движок мог заменить свой после нас — тогда цепочка ставится заново)
static void SpewInstall()
{
    HMODULE t = GetModuleHandleA("tier0.dll");

    if (!t)
    {
        return;
    }

    SpewGetFn get = (SpewGetFn)GetProcAddress(t, "GetSpewOutputFunc");
    SpewSetFn set = (SpewSetFn)GetProcAddress(t, "SpewOutputFunc");

    if (!get || !set)
    {
        return;
    }

    SpewFn cur = get();

    if (cur != SpewHook)
    {
        spewOld = cur;
        set(SpewHook);
        Log("tier0: console hook (old %lX)", (ULONG)(ULONG_PTR)cur);
    }
}

// накопленное — хосту, по строке (вызывать из потока устройства)
static void SpewPump()
{
    while (InterlockedExchange(&spewLock, 1))
    {
        Sleep(0);
    }

    ULONG len = spewLen;
    memcpy(spewOut, spewBuf, len);
    spewLen = 0;
    InterlockedExchange(&spewLock, 0);

    char line[600];
    ULONG at = 0;

    for (ULONG i = 0; i <= len; i++)
    {
        char c = i < len ? spewOut[i] : '\n';

        if (c == '\n' || at >= 500)
        {
            if (at)
            {
                line[at] = 0;
                char text[620];
                wsprintfA(text, "con %s", line);
                Gpu::HostText(text);
            }

            at = 0;

            if (c == '\n')
            {
                continue;
            }
        }

        if (c != '\r')
        {
            line[at++] = c;
        }
    }
}

// ============================================================
// буферы вершин и индексов: копия в памяти программы + буфер карты
// ============================================================

class VertexBuffer : public IDirect3DVertexBuffer9
{
public:
    LONG refs;
    Device* dev;
    DWORD priority;
    ULONG size, usage, fvf;
    D3DPOOL pool;
    BYTE* mem;
    ULONG sid;
    ULONG dirtyLo, dirtyHi;
    int locks;

    VertexBuffer(Device* d, ULONG bytes, DWORD use, DWORD f, D3DPOOL p);
    void Destroy();
    void Upload();

    UNKNOWN_METHODS(IDirect3DVertexBuffer9)
    RESOURCE_METHODS(D3DRTYPE_VERTEXBUFFER)

    STDMETHOD(Lock)(UINT offset, UINT bytes, void** data, DWORD flags)
    {
        if (!data || offset > size)
        {
            return D3DERR_INVALIDCALL;
        }

        if (bytes == 0 || offset + bytes > size)
        {
            bytes = size - offset;
        }

        *data = mem + offset;

        if (!(flags & D3DLOCK_READONLY))
        {
            if (dirtyHi <= dirtyLo)
            {
                dirtyLo = offset;
                dirtyHi = offset + bytes;
            }
            else
            {
                if (offset < dirtyLo) dirtyLo = offset;
                if (offset + bytes > dirtyHi) dirtyHi = offset + bytes;
            }
        }

        locks++;
        return D3D_OK;
    }

    STDMETHOD(Unlock)()
    {
        if (locks > 0 && --locks == 0)
        {
            Upload();
        }

        return D3D_OK;
    }

    STDMETHOD(GetDesc)(D3DVERTEXBUFFER_DESC* d)
    {
        if (!d) return D3DERR_INVALIDCALL;
        d->Format = D3DFMT_VERTEXDATA;
        d->Type = D3DRTYPE_VERTEXBUFFER;
        d->Usage = usage;
        d->Pool = pool;
        d->Size = size;
        d->FVF = fvf;
        return D3D_OK;
    }
};

class IndexBuffer : public IDirect3DIndexBuffer9
{
public:
    LONG refs;
    Device* dev;
    DWORD priority;
    ULONG size, usage;
    D3DFORMAT format;
    D3DPOOL pool;
    BYTE* mem;
    ULONG sid;
    ULONG dirtyLo, dirtyHi;
    int locks;

    IndexBuffer(Device* d, ULONG bytes, DWORD use, D3DFORMAT f, D3DPOOL p);
    void Destroy();
    void Upload();

    UNKNOWN_METHODS(IDirect3DIndexBuffer9)
    RESOURCE_METHODS(D3DRTYPE_INDEXBUFFER)

    STDMETHOD(Lock)(UINT offset, UINT bytes, void** data, DWORD flags)
    {
        if (!data || offset > size)
        {
            return D3DERR_INVALIDCALL;
        }

        if (bytes == 0 || offset + bytes > size)
        {
            bytes = size - offset;
        }

        *data = mem + offset;

        if (!(flags & D3DLOCK_READONLY))
        {
            if (dirtyHi <= dirtyLo)
            {
                dirtyLo = offset;
                dirtyHi = offset + bytes;
            }
            else
            {
                if (offset < dirtyLo) dirtyLo = offset;
                if (offset + bytes > dirtyHi) dirtyHi = offset + bytes;
            }
        }

        locks++;
        return D3D_OK;
    }

    STDMETHOD(Unlock)()
    {
        if (locks > 0 && --locks == 0)
        {
            Upload();
        }

        return D3D_OK;
    }

    STDMETHOD(GetDesc)(D3DINDEXBUFFER_DESC* d)
    {
        if (!d) return D3DERR_INVALIDCALL;
        d->Format = format;
        d->Type = D3DRTYPE_INDEXBUFFER;
        d->Usage = usage;
        d->Pool = pool;
        d->Size = size;
        return D3D_OK;
    }
};

// ============================================================
// текстуры и поверхности
// ============================================================

struct Level
{
    ULONG w, h, pitch, rows;
    BYTE* mem;          // копия в памяти программы (выделяется при первом Lock)
    bool dirty;
};

class Surface;

// общая часть 2D- и кубической текстуры
class TexCore
{
public:
    Device* dev;
    ULONG sid;              // 0 — только память программы (D3DPOOL_SYSTEMMEM / SCRATCH)
    ULONG w, h, levels, faces;
    D3DFORMAT format;
    DWORD usage;
    D3DPOOL pool;
    Level* lv;              // faces * levels
    Surface** surf;         // объекты поверхностей уровней (по запросу)
    DWORD lod;
    D3DTEXTUREFILTERTYPE autoFilter;

    ULONG vbytes;           // сколько «видеопамяти» занято (только D3DPOOL_DEFAULT)

    // D3DERR_OUTOFVIDEOMEMORY — видеопамять (VramBudget) кончилась; объект тогда пустой, Free не нужен
    HRESULT Init(Device* d, ULONG width, ULONG height, ULONG lev, ULONG fc, DWORD use, D3DFORMAT f, D3DPOOL p);
    void Free();
    Level* L(ULONG face, ULONG level) { return lv + face * levels + level; }
    HRESULT Lock(ULONG face, ULONG level, D3DLOCKED_RECT* r, CONST RECT* rect, DWORD flags);
    HRESULT Unlock(ULONG face, ULONG level);
    void UploadLevel(ULONG face, ULONG level);
    HRESULT Desc(ULONG level, D3DSURFACE_DESC* d);
    HRESULT GetSurface(IUnknown* owner, ULONG face, ULONG level, IDirect3DSurface9** out);
    bool CanRender() const { return (usage & (D3DUSAGE_RENDERTARGET | D3DUSAGE_DEPTHSTENCIL)) != 0; }
};

class Texture : public IDirect3DTexture9
{
public:
    LONG refs;
    DWORD priority;
    TexCore t;

    void Destroy() { t.Free(); }

    UNKNOWN_METHODS(IDirect3DTexture9)
    RESOURCE_METHODS(D3DRTYPE_TEXTURE)

    STDMETHOD_(DWORD, SetLOD)(DWORD l) { DWORD o = t.lod; t.lod = l; return o; }
    STDMETHOD_(DWORD, GetLOD)() { return t.lod; }
    STDMETHOD_(DWORD, GetLevelCount)() { return t.levels; }
    STDMETHOD(SetAutoGenFilterType)(D3DTEXTUREFILTERTYPE f) { t.autoFilter = f; return D3D_OK; }
    STDMETHOD_(D3DTEXTUREFILTERTYPE, GetAutoGenFilterType)() { return t.autoFilter; }
    STDMETHOD_(void, GenerateMipSubLevels)() {}
    STDMETHOD(GetLevelDesc)(UINT level, D3DSURFACE_DESC* d) { return t.Desc(level, d); }
    STDMETHOD(GetSurfaceLevel)(UINT level, IDirect3DSurface9** out) { return t.GetSurface(this, 0, level, out); }
    STDMETHOD(LockRect)(UINT level, D3DLOCKED_RECT* r, CONST RECT* rect, DWORD flags) { return t.Lock(0, level, r, rect, flags); }
    STDMETHOD(UnlockRect)(UINT level) { return t.Unlock(0, level); }
    STDMETHOD(AddDirtyRect)(CONST RECT*) { return D3D_OK; }
};

class CubeTexture : public IDirect3DCubeTexture9
{
public:
    LONG refs;
    DWORD priority;
    TexCore t;

    void Destroy() { t.Free(); }

    UNKNOWN_METHODS(IDirect3DCubeTexture9)
    RESOURCE_METHODS(D3DRTYPE_CUBETEXTURE)

    STDMETHOD_(DWORD, SetLOD)(DWORD l) { DWORD o = t.lod; t.lod = l; return o; }
    STDMETHOD_(DWORD, GetLOD)() { return t.lod; }
    STDMETHOD_(DWORD, GetLevelCount)() { return t.levels; }
    STDMETHOD(SetAutoGenFilterType)(D3DTEXTUREFILTERTYPE f) { t.autoFilter = f; return D3D_OK; }
    STDMETHOD_(D3DTEXTUREFILTERTYPE, GetAutoGenFilterType)() { return t.autoFilter; }
    STDMETHOD_(void, GenerateMipSubLevels)() {}
    STDMETHOD(GetLevelDesc)(UINT level, D3DSURFACE_DESC* d) { return t.Desc(level, d); }
    STDMETHOD(GetCubeMapSurface)(D3DCUBEMAP_FACES face, UINT level, IDirect3DSurface9** out)
    {
        return (ULONG)face < 6 ? t.GetSurface(this, (ULONG)face, level, out) : D3DERR_INVALIDCALL;
    }
    STDMETHOD(LockRect)(D3DCUBEMAP_FACES face, UINT level, D3DLOCKED_RECT* r, CONST RECT* rect, DWORD flags)
    {
        return (ULONG)face < 6 ? t.Lock((ULONG)face, level, r, rect, flags) : D3DERR_INVALIDCALL;
    }
    STDMETHOD(UnlockRect)(D3DCUBEMAP_FACES face, UINT level) { return (ULONG)face < 6 ? t.Unlock((ULONG)face, level) : D3DERR_INVALIDCALL; }
    STDMETHOD(AddDirtyRect)(D3DCUBEMAP_FACES, CONST RECT*) { return D3D_OK; }
};

// поверхность: уровень текстуры (tex) или отдельная (цель рисования, глубина, внеэкранная)
class Surface : public IDirect3DSurface9
{
public:
    LONG refs;
    Device* dev;
    DWORD priority;
    IUnknown* owner;        // текстура-владелец (держит ссылку) или NULL
    TexCore* tex;
    ULONG face, level;
    // отдельная поверхность
    ULONG sid, w, h, pitch, rows;
    D3DFORMAT format;
    DWORD usage;
    D3DPOOL pool;
    BYTE* mem;
    bool lockable;
    HDC gdc;
    HBITMAP gbmp;
    void* gbits;

    void Destroy();
    ULONG Sid() const { return tex ? tex->sid : sid; }
    ULONG Face() const { return tex ? face : 0; }
    ULONG Mip() const { return tex ? level : 0; }
    ULONG Width() const { return tex ? tex->L(face, level)->w : w; }
    ULONG Height() const { return tex ? tex->L(face, level)->h : h; }
    D3DFORMAT Format() const { return tex ? tex->format : format; }

    // уровень текстуры держит текстуру, пока на него есть ссылки; сам объект живёт, пока жива текстура
    STDMETHOD(QueryInterface)(REFIID riid, void** out)
    {
        if (!out) return E_POINTER;
        if (GuidEq(riid, IID_IUnknown) || GuidEq(riid, IID_IDirect3DSurface9) || GuidEq(riid, IID_IDirect3DResource9))
        {
            *out = this;
            AddRef();
            return S_OK;
        }
        *out = NULL;
        return E_NOINTERFACE;
    }
    STDMETHOD_(ULONG, AddRef)()
    {
        LONG r = InterlockedIncrement(&refs);
        if (tex && owner) owner->AddRef();
        return (ULONG)r;
    }
    STDMETHOD_(ULONG, Release)()
    {
        IUnknown* o = tex ? owner : NULL;
        LONG r = InterlockedDecrement(&refs);
        if (r == 0 && !tex)
        {
            Destroy();
            delete this;
        }
        if (o) o->Release();
        return (ULONG)r;
    }
    RESOURCE_METHODS(D3DRTYPE_SURFACE)

    STDMETHOD(GetContainer)(REFIID riid, void** out)
    {
        if (!out) return D3DERR_INVALIDCALL;
        if (owner) return owner->QueryInterface(riid, out);
        *out = NULL;
        return E_NOINTERFACE;
    }

    STDMETHOD(GetDesc)(D3DSURFACE_DESC* d);
    STDMETHOD(LockRect)(D3DLOCKED_RECT* r, CONST RECT* rect, DWORD flags);
    STDMETHOD(UnlockRect)();
    STDMETHOD(GetDC)(HDC* out);
    STDMETHOD(ReleaseDC)(HDC h);
};

// ============================================================
// описания вершин, шейдеры, запросы, блоки состояний
// ============================================================

class VertexDecl : public IDirect3DVertexDeclaration9
{
public:
    LONG refs;
    Device* dev;
    D3DVERTEXELEMENT9 e[65];
    ULONG count;            // без D3DDECL_END
    DWORD fvf;              // создано из FVF (0 — нет)

    void Destroy() {}

    UNKNOWN_METHODS(IDirect3DVertexDeclaration9)
    STDMETHOD(GetDevice)(IDirect3DDevice9** out);
    STDMETHOD(GetDeclaration)(D3DVERTEXELEMENT9* out, UINT* num)
    {
        if (!num) return D3DERR_INVALIDCALL;

        if (out)
        {
            for (ULONG i = 0; i <= count; i++)
            {
                out[i] = e[i];
            }
        }

        *num = count + 1;
        return D3D_OK;
    }
};

class Shader : public IDirect3DVertexShader9   // и пиксельный: таблица методов та же
{
public:
    LONG refs;
    Device* dev;
    ULONG id, type;         // type 1 — вершинный, 2 — пиксельный
    DWORD* code;
    ULONG words;

    void Destroy();

    UNKNOWN_METHODS(IDirect3DVertexShader9)
    STDMETHOD(GetDevice)(IDirect3DDevice9** out);
    STDMETHOD(GetFunction)(void* out, UINT* size)
    {
        if (!size) return D3DERR_INVALIDCALL;

        if (out)
        {
            if (*size < words * 4) return D3DERR_INVALIDCALL;
            memcpy(out, code, words * 4);
        }

        *size = words * 4;
        return D3D_OK;
    }
};

class Query : public IDirect3DQuery9
{
public:
    LONG refs;
    Device* dev;
    D3DQUERYTYPE type;

    void Destroy() {}

    UNKNOWN_METHODS(IDirect3DQuery9)
    STDMETHOD(GetDevice)(IDirect3DDevice9** out);
    STDMETHOD_(D3DQUERYTYPE, GetType)() { return type; }
    STDMETHOD_(DWORD, GetDataSize)()
    {
        switch (type)
        {
        case D3DQUERYTYPE_EVENT: return sizeof(BOOL);
        case D3DQUERYTYPE_OCCLUSION: return sizeof(DWORD);
        case D3DQUERYTYPE_TIMESTAMP: return sizeof(UINT64);
        case D3DQUERYTYPE_TIMESTAMPDISJOINT: return sizeof(BOOL);
        case D3DQUERYTYPE_TIMESTAMPFREQ: return sizeof(UINT64);
        default: return 0;
        }
    }
    STDMETHOD(Issue)(DWORD) { return D3D_OK; }
    STDMETHOD(GetData)(void* data, DWORD size, DWORD)
    {
        // всё выполняется синхронно: результат готов сразу
        if (data && size)
        {
            memset(data, 0, size);

            switch (type)
            {
            case D3DQUERYTYPE_EVENT: if (size >= 4) *(BOOL*)data = TRUE; break;
            case D3DQUERYTYPE_OCCLUSION: if (size >= 4) *(DWORD*)data = 1000; break;
            case D3DQUERYTYPE_TIMESTAMP: if (size >= 4) *(DWORD*)data = GetTickCount() * 1000; break;
            case D3DQUERYTYPE_TIMESTAMPFREQ: if (size >= 4) *(DWORD*)data = 1000000; break;
            default: break;
            }
        }

        return S_OK;
    }
};

// состояние устройства, которое пишут блоки состояний
enum
{
    NumTransforms = 14,     // мир, вид, проекция, текстуры 0..7, мир 1..3
    MaxStages = 8,
    MaxSamplers = 16,
    NumStreams = 16,
    VsConsts = 256,
    PsConsts = 224
};

struct Stream
{
    VertexBuffer* vb;
    ULONG offset, stride, freq;
};

struct State
{
    // ссылки (AddRef делает владелец)
    IDirect3DBaseTexture9* tex[MaxSamplers];
    Stream stream[NumStreams];
    IndexBuffer* ib;
    VertexDecl* decl;
    Shader* vs;
    Shader* ps;
    // значения
    DWORD fvf;
    DWORD rs[256];
    DWORD tss[MaxStages][33];
    DWORD ss[MaxSamplers][14];
    D3DMATRIX tr[NumTransforms];
    D3DVIEWPORT9 vp;
    RECT scissor;
    D3DMATERIAL9 material;
    float clip[6][4];
    float vsF[VsConsts][4];
    int vsI[16][4];
    BOOL vsB[16];
    float psF[PsConsts][4];
    int psI[16][4];
    BOOL psB[16];
};

// маска записанного в блок: по одному биту на 4 байта State
enum { StateWords = sizeof(State) / 4 };

struct StateMask
{
    ULONG bits[(StateWords + 31) / 32];

    void Set(const void* field, ULONG bytes, const State* base)
    {
        ULONG from = (ULONG)((const BYTE*)field - (const BYTE*)base) / 4, to = from + (bytes + 3) / 4;

        for (ULONG i = from; i < to; i++)
        {
            bits[i >> 5] |= 1u << (i & 31);
        }
    }

    bool Has(ULONG word) const { return (bits[word >> 5] >> (word & 31)) & 1; }
};

class StateBlock : public IDirect3DStateBlock9
{
public:
    LONG refs;
    Device* dev;
    State s;
    StateMask mask;

    void Destroy();

    UNKNOWN_METHODS(IDirect3DStateBlock9)
    STDMETHOD(GetDevice)(IDirect3DDevice9** out);
    STDMETHOD(Capture)();
    STDMETHOD(Apply)();
};

class SwapChain;

// ============================================================
// IDirect3D9
// ============================================================

class Direct3D : public IDirect3D9
{
public:
    LONG refs;

    void Destroy() {}

    UNKNOWN_METHODS(IDirect3D9)

    STDMETHOD(RegisterSoftwareDevice)(void*) { return D3DERR_NOTAVAILABLE; }
    STDMETHOD_(UINT, GetAdapterCount)() { return 1; }

    STDMETHOD(GetAdapterIdentifier)(UINT adapter, DWORD, D3DADAPTER_IDENTIFIER9* id)
    {
        if (adapter || !id) return D3DERR_INVALIDCALL;
        memset(id, 0, sizeof(*id));
        lstrcpyA(id->Driver, "dimoboxd.dll");
        lstrcpyA(id->Description, "Dimobox GPU (Direct3D 9)");
        lstrcpyA(id->DeviceName, "\\\\.\\DISPLAY1");
        id->DriverVersion.HighPart = 0x00060000 | 14;
        id->DriverVersion.LowPart = 0x00000001;
        id->VendorId = DGPU_VENDOR;
        id->DeviceId = DGPU_DEVICE;
        id->DeviceIdentifier.Data1 = 0xD1B00001;
        id->WHQLLevel = 1;
        return D3D_OK;
    }

    // режимы — из драйвера экрана (32 бит -> X8R8G8B8, 16 бит -> R5G6B5)
    static bool ModeAt(D3DFORMAT format, UINT index, D3DDISPLAYMODE* out)
    {
        DEVMODEA dm;
        DWORD bpp = format == D3DFMT_R5G6B5 ? 16 : 32;
        UINT found = 0;

        if (format != D3DFMT_X8R8G8B8 && format != D3DFMT_R5G6B5 && format != D3DFMT_A8R8G8B8)
        {
            return false;
        }

        for (DWORD i = 0;; i++)
        {
            memset(&dm, 0, sizeof(dm));
            dm.dmSize = sizeof(dm);

            if (!EnumDisplaySettingsA(NULL, i, &dm))
            {
                return false;
            }

            if (dm.dmBitsPerPel != bpp)
            {
                continue;
            }

            if (found++ == index)
            {
                if (out)
                {
                    out->Width = dm.dmPelsWidth;
                    out->Height = dm.dmPelsHeight;
                    out->RefreshRate = dm.dmDisplayFrequency > 1 ? dm.dmDisplayFrequency : 60;
                    out->Format = bpp == 16 ? D3DFMT_R5G6B5 : D3DFMT_X8R8G8B8;
                }

                return true;
            }
        }
    }

    STDMETHOD_(UINT, GetAdapterModeCount)(UINT adapter, D3DFORMAT format)
    {
        UINT n = 0;

        while (!adapter && ModeAt(format, n, NULL) && n < 400)
        {
            n++;
        }

        return n;
    }

    STDMETHOD(EnumAdapterModes)(UINT adapter, D3DFORMAT format, UINT mode, D3DDISPLAYMODE* out)
    {
        return !adapter && out && ModeAt(format, mode, out) ? D3D_OK : D3DERR_INVALIDCALL;
    }

    STDMETHOD(GetAdapterDisplayMode)(UINT adapter, D3DDISPLAYMODE* out)
    {
        DEVMODEA dm;

        if (adapter || !out) return D3DERR_INVALIDCALL;

        memset(&dm, 0, sizeof(dm));
        dm.dmSize = sizeof(dm);
        EnumDisplaySettingsA(NULL, ENUM_CURRENT_SETTINGS, &dm);
        out->Width = dm.dmPelsWidth;
        out->Height = dm.dmPelsHeight;
        out->RefreshRate = dm.dmDisplayFrequency > 1 ? dm.dmDisplayFrequency : 60;
        out->Format = dm.dmBitsPerPel == 16 ? D3DFMT_R5G6B5 : D3DFMT_X8R8G8B8;
        return D3D_OK;
    }

    STDMETHOD(CheckDeviceType)(UINT adapter, D3DDEVTYPE type, D3DFORMAT display, D3DFORMAT back, BOOL)
    {
        if (adapter || type != D3DDEVTYPE_HAL) return D3DERR_NOTAVAILABLE;
        if (display != D3DFMT_X8R8G8B8 && display != D3DFMT_R5G6B5 && display != D3DFMT_UNKNOWN) return D3DERR_NOTAVAILABLE;
        if (back != D3DFMT_X8R8G8B8 && back != D3DFMT_A8R8G8B8 && back != D3DFMT_R5G6B5 && back != D3DFMT_UNKNOWN &&
            back != D3DFMT_X1R5G5B5 && back != D3DFMT_A1R5G5B5) return D3DERR_NOTAVAILABLE;
        return D3D_OK;
    }

    STDMETHOD(CheckDeviceFormat)(UINT adapter, D3DDEVTYPE type, D3DFORMAT, DWORD usage, D3DRESOURCETYPE rtype, D3DFORMAT f)
    {
        if (adapter || type != D3DDEVTYPE_HAL) return D3DERR_NOTAVAILABLE;

        if (rtype == D3DRTYPE_VOLUMETEXTURE || rtype == D3DRTYPE_VOLUME) return D3DERR_NOTAVAILABLE;

        if (f == D3DFMT_INDEX16 || f == D3DFMT_INDEX32 || f == D3DFMT_VERTEXDATA)
        {
            return rtype == D3DRTYPE_INDEXBUFFER || rtype == D3DRTYPE_VERTEXBUFFER ? D3D_OK : D3DERR_NOTAVAILABLE;
        }

        if (usage & (D3DUSAGE_QUERY_VERTEXTEXTURE | D3DUSAGE_QUERY_LEGACYBUMPMAP | D3DUSAGE_QUERY_SRGBREAD |
            D3DUSAGE_QUERY_SRGBWRITE | D3DUSAGE_QUERY_WRAPANDMIP | D3DUSAGE_DMAP))
        {
            if (usage & (D3DUSAGE_QUERY_VERTEXTEXTURE | D3DUSAGE_DMAP | D3DUSAGE_QUERY_SRGBREAD | D3DUSAGE_QUERY_SRGBWRITE))
            {
                return D3DERR_NOTAVAILABLE;
            }
        }

        if (usage & D3DUSAGE_DEPTHSTENCIL)
        {
            return IsDepth(f) && f != D3DFMT_D16_LOCKABLE && f != D3DFMT_D32F_LOCKABLE ? D3D_OK : D3DERR_NOTAVAILABLE;
        }

        if (usage & D3DUSAGE_RENDERTARGET)
        {
            return f == D3DFMT_X8R8G8B8 || f == D3DFMT_A8R8G8B8 || f == D3DFMT_R5G6B5 || f == D3DFMT_A16B16G16R16F ||
                f == D3DFMT_R32F || f == D3DFMT_A32B32G32R32F ? D3D_OK : D3DERR_NOTAVAILABLE;
        }

        if (IsDepth(f))
        {
            return rtype == D3DRTYPE_SURFACE || rtype == D3DRTYPE_TEXTURE ? D3D_OK : D3DERR_NOTAVAILABLE;
        }

        if (usage & D3DUSAGE_AUTOGENMIPMAP)
        {
            return D3DOK_NOAUTOGEN;
        }

        return SvgaFormat(f) ? D3D_OK : D3DERR_NOTAVAILABLE;
    }

    STDMETHOD(CheckDeviceMultiSampleType)(UINT adapter, D3DDEVTYPE, D3DFORMAT, BOOL, D3DMULTISAMPLE_TYPE ms, DWORD* quality)
    {
        if (quality) *quality = 1;
        return !adapter && ms == D3DMULTISAMPLE_NONE ? D3D_OK : D3DERR_NOTAVAILABLE;
    }

    STDMETHOD(CheckDepthStencilMatch)(UINT adapter, D3DDEVTYPE, D3DFORMAT, D3DFORMAT, D3DFORMAT ds)
    {
        return !adapter && IsDepth(ds) ? D3D_OK : D3DERR_NOTAVAILABLE;
    }

    STDMETHOD(CheckDeviceFormatConversion)(UINT adapter, D3DDEVTYPE, D3DFORMAT src, D3DFORMAT dst)
    {
        return !adapter && SvgaFormat(src) && SvgaFormat(dst) ? D3D_OK : D3DERR_NOTAVAILABLE;
    }

    STDMETHOD(GetDeviceCaps)(UINT adapter, D3DDEVTYPE type, D3DCAPS9* caps);

    STDMETHOD_(HMONITOR, GetAdapterMonitor)(UINT)
    {
        POINT p = { 0, 0 };
        return MonitorFromPoint(p, MONITOR_DEFAULTTOPRIMARY);
    }

    STDMETHOD(CreateDevice)(UINT adapter, D3DDEVTYPE type, HWND focus, DWORD flags, D3DPRESENT_PARAMETERS* pp, IDirect3DDevice9** out);
};

static void FillCaps(D3DCAPS9* c)
{
    memset(c, 0, sizeof(*c));
    c->DeviceType = D3DDEVTYPE_HAL;
    c->AdapterOrdinal = 0;
    c->Caps = 0;
    c->Caps2 = D3DCAPS2_DYNAMICTEXTURES | D3DCAPS2_FULLSCREENGAMMA | D3DCAPS2_CANAUTOGENMIPMAP;
    c->Caps3 = D3DCAPS3_ALPHA_FULLSCREEN_FLIP_OR_DISCARD | D3DCAPS3_COPY_TO_VIDMEM | D3DCAPS3_COPY_TO_SYSTEMMEM;
    c->PresentationIntervals = D3DPRESENT_INTERVAL_IMMEDIATE | D3DPRESENT_INTERVAL_ONE;
    c->CursorCaps = D3DCURSORCAPS_COLOR;
    c->DevCaps = D3DDEVCAPS_EXECUTESYSTEMMEMORY | D3DDEVCAPS_EXECUTEVIDEOMEMORY | D3DDEVCAPS_TLVERTEXSYSTEMMEMORY |
        D3DDEVCAPS_TLVERTEXVIDEOMEMORY | D3DDEVCAPS_TEXTURESYSTEMMEMORY | D3DDEVCAPS_TEXTUREVIDEOMEMORY |
        D3DDEVCAPS_DRAWPRIMTLVERTEX | D3DDEVCAPS_CANRENDERAFTERFLIP | D3DDEVCAPS_TEXTURENONLOCALVIDMEM |
        D3DDEVCAPS_DRAWPRIMITIVES2 | D3DDEVCAPS_DRAWPRIMITIVES2EX | D3DDEVCAPS_HWTRANSFORMANDLIGHT |
        D3DDEVCAPS_CANBLTSYSTONONLOCAL | D3DDEVCAPS_HWRASTERIZATION | D3DDEVCAPS_PUREDEVICE;
    c->PrimitiveMiscCaps = D3DPMISCCAPS_MASKZ | D3DPMISCCAPS_CULLNONE | D3DPMISCCAPS_CULLCW | D3DPMISCCAPS_CULLCCW |
        D3DPMISCCAPS_COLORWRITEENABLE | D3DPMISCCAPS_CLIPTLVERTS | D3DPMISCCAPS_TSSARGTEMP | D3DPMISCCAPS_BLENDOP |
        D3DPMISCCAPS_SEPARATEALPHABLEND | D3DPMISCCAPS_MRTPOSTPIXELSHADERBLENDING | D3DPMISCCAPS_FOGVERTEXCLAMPED;
    c->RasterCaps = D3DPRASTERCAPS_DITHER | D3DPRASTERCAPS_ZTEST | D3DPRASTERCAPS_FOGVERTEX | D3DPRASTERCAPS_FOGTABLE |
        D3DPRASTERCAPS_MIPMAPLODBIAS | D3DPRASTERCAPS_FOGRANGE | D3DPRASTERCAPS_SCISSORTEST |
        D3DPRASTERCAPS_SLOPESCALEDEPTHBIAS | D3DPRASTERCAPS_DEPTHBIAS;
    c->ZCmpCaps = 0xFF;
    c->SrcBlendCaps = 0x1FFF;
    c->DestBlendCaps = 0x1FFF;
    c->AlphaCmpCaps = 0xFF;
    c->ShadeCaps = D3DPSHADECAPS_COLORGOURAUDRGB | D3DPSHADECAPS_SPECULARGOURAUDRGB | D3DPSHADECAPS_ALPHAGOURAUDBLEND |
        D3DPSHADECAPS_FOGGOURAUD;
    c->TextureCaps = D3DPTEXTURECAPS_PERSPECTIVE | D3DPTEXTURECAPS_ALPHA | D3DPTEXTURECAPS_PROJECTED |
        D3DPTEXTURECAPS_CUBEMAP | D3DPTEXTURECAPS_MIPMAP | D3DPTEXTURECAPS_MIPCUBEMAP;
    c->TextureFilterCaps = D3DPTFILTERCAPS_MINFPOINT | D3DPTFILTERCAPS_MINFLINEAR | D3DPTFILTERCAPS_MIPFPOINT |
        D3DPTFILTERCAPS_MIPFLINEAR | D3DPTFILTERCAPS_MAGFPOINT | D3DPTFILTERCAPS_MAGFLINEAR;
    c->CubeTextureFilterCaps = c->TextureFilterCaps;
    c->VolumeTextureFilterCaps = 0;
    c->TextureAddressCaps = D3DPTADDRESSCAPS_WRAP | D3DPTADDRESSCAPS_MIRROR | D3DPTADDRESSCAPS_CLAMP |
        D3DPTADDRESSCAPS_BORDER | D3DPTADDRESSCAPS_INDEPENDENTUV | D3DPTADDRESSCAPS_MIRRORONCE;
    c->LineCaps = D3DLINECAPS_TEXTURE | D3DLINECAPS_ZTEST | D3DLINECAPS_BLEND | D3DLINECAPS_ALPHACMP | D3DLINECAPS_FOG;
    c->MaxTextureWidth = 4096;
    c->MaxTextureHeight = 4096;
    c->MaxVolumeExtent = 0;
    c->MaxTextureRepeat = 8192;
    c->MaxTextureAspectRatio = 4096;
    c->MaxAnisotropy = 1;
    c->MaxVertexW = 1e10f;
    c->GuardBandLeft = -8192.0f;
    c->GuardBandTop = -8192.0f;
    c->GuardBandRight = 8192.0f;
    c->GuardBandBottom = 8192.0f;
    c->ExtentsAdjust = 0.0f;
    c->StencilCaps = 0x1FF;
    c->FVFCaps = 8 | D3DFVFCAPS_PSIZE;
    c->TextureOpCaps = D3DTEXOPCAPS_DISABLE | D3DTEXOPCAPS_SELECTARG1 | D3DTEXOPCAPS_SELECTARG2 | D3DTEXOPCAPS_MODULATE |
        D3DTEXOPCAPS_MODULATE2X | D3DTEXOPCAPS_MODULATE4X | D3DTEXOPCAPS_ADD | D3DTEXOPCAPS_ADDSIGNED |
        D3DTEXOPCAPS_ADDSIGNED2X | D3DTEXOPCAPS_SUBTRACT | D3DTEXOPCAPS_ADDSMOOTH | D3DTEXOPCAPS_BLENDDIFFUSEALPHA |
        D3DTEXOPCAPS_BLENDTEXTUREALPHA | D3DTEXOPCAPS_BLENDFACTORALPHA | D3DTEXOPCAPS_BLENDTEXTUREALPHAPM |
        D3DTEXOPCAPS_BLENDCURRENTALPHA;
    // 8 — как у настоящих карт DX9: Source (HL2) привязывает текстуры к стадиям 4..7 и без них не рисует мир.
    // Фиксированный конвейер хоста считает только первые 4 стадии, шейдеры видят все 16 сэмплеров
    c->MaxTextureBlendStages = 8;
    c->MaxSimultaneousTextures = 8;
    c->VertexProcessingCaps = D3DVTXPCAPS_TEXGEN | D3DVTXPCAPS_MATERIALSOURCE7 | D3DVTXPCAPS_DIRECTIONALLIGHTS |
        D3DVTXPCAPS_POSITIONALLIGHTS | D3DVTXPCAPS_LOCALVIEWER;
    c->MaxActiveLights = 8;
    c->MaxUserClipPlanes = 6;
    c->MaxVertexBlendMatrices = 1;
    c->MaxVertexBlendMatrixIndex = 0;
    c->MaxPointSize = 64.0f;
    c->MaxPrimitiveCount = 0xFFFFF;
    c->MaxVertexIndex = 0xFFFFFF;
    c->MaxStreams = 16;
    c->MaxStreamStride = 255;
    c->VertexShaderVersion = D3DVS_VERSION(3, 0);
    c->MaxVertexShaderConst = 256;
    c->PixelShaderVersion = D3DPS_VERSION(3, 0);
    c->PixelShader1xMaxValue = 8.0f;
    c->DevCaps2 = D3DDEVCAPS2_STREAMOFFSET | D3DDEVCAPS2_VERTEXELEMENTSCANSHARESTREAMOFFSET;
    c->MaxNpatchTessellationLevel = 0.0f;
    c->MasterAdapterOrdinal = 0;
    c->AdapterOrdinalInGroup = 0;
    c->NumberOfAdaptersInGroup = 1;
    c->DeclTypes = D3DDTCAPS_UBYTE4 | D3DDTCAPS_UBYTE4N | D3DDTCAPS_SHORT2N | D3DDTCAPS_SHORT4N | D3DDTCAPS_USHORT2N |
        D3DDTCAPS_USHORT4N | D3DDTCAPS_UDEC3 | D3DDTCAPS_DEC3N | D3DDTCAPS_FLOAT16_2 | D3DDTCAPS_FLOAT16_4;
    c->NumSimultaneousRTs = 1;
    c->StretchRectFilterCaps = D3DPTFILTERCAPS_MINFPOINT | D3DPTFILTERCAPS_MINFLINEAR | D3DPTFILTERCAPS_MAGFPOINT |
        D3DPTFILTERCAPS_MAGFLINEAR;
    c->VS20Caps.Caps = D3DVS20CAPS_PREDICATION;
    c->VS20Caps.DynamicFlowControlDepth = 24;
    c->VS20Caps.NumTemps = 32;
    c->VS20Caps.StaticFlowControlDepth = 4;
    c->PS20Caps.Caps = D3DPS20CAPS_ARBITRARYSWIZZLE | D3DPS20CAPS_GRADIENTINSTRUCTIONS | D3DPS20CAPS_PREDICATION |
        D3DPS20CAPS_NODEPENDENTREADLIMIT | D3DPS20CAPS_NOTEXINSTRUCTIONLIMIT;
    c->PS20Caps.DynamicFlowControlDepth = 24;
    c->PS20Caps.NumTemps = 32;
    c->PS20Caps.StaticFlowControlDepth = 4;
    c->PS20Caps.NumInstructionSlots = 512;
    c->VertexTextureFilterCaps = 0;
    c->MaxVShaderInstructionsExecuted = 65535;
    c->MaxPShaderInstructionsExecuted = 65535;
    c->MaxVertexShader30InstructionSlots = 512;
    c->MaxPixelShader30InstructionSlots = 512;
}

HRESULT Direct3D::GetDeviceCaps(UINT adapter, D3DDEVTYPE type, D3DCAPS9* caps)
{
    if (adapter || !caps) return D3DERR_INVALIDCALL;
    if (type != D3DDEVTYPE_HAL) return D3DERR_NOTAVAILABLE;
    FillCaps(caps);
    return D3D_OK;
}

// ============================================================
// перевод состояний D3D9 -> SVGA3D
// ============================================================

// D3DRENDERSTATETYPE -> SVGA3dRenderStateName (0 — не передаётся)
static BYTE rsMap[256];

static void InitMaps()
{
    static bool done;

    if (done)
    {
        return;
    }

    done = true;

    const BYTE pairs[][2] =
    {
        { 7, 1 }, { 14, 2 }, { 15, 3 }, { 19, 32 }, { 20, 33 }, { 22, 35 }, { 23, 36 }, { 24, 42 }, { 25, 37 },
        { 26, 4 }, { 27, 5 }, { 28, 6 }, { 29, 7 }, { 34, 25 }, { 36, 16 }, { 37, 17 }, { 38, 18 }, { 48, 46 },
        { 52, 8 }, { 53, 39 }, { 54, 40 }, { 55, 41 }, { 56, 38 }, { 57, 13 }, { 58, 14 }, { 59, 15 }, { 60, 53 },
        { 137, 9 }, { 139, 26 }, { 141, 48 }, { 142, 54 }, { 143, 10 }, { 145, 49 }, { 146, 50 }, { 147, 51 },
        { 148, 52 }, { 151, 62 }, { 152, 27 }, { 154, 19 }, { 155, 20 }, { 156, 11 }, { 157, 12 }, { 158, 22 },
        { 159, 23 }, { 160, 24 }, { 166, 21 }, { 168, 47 }, { 171, 34 }, { 174, 55 }, { 175, 63 }, { 185, 57 },
        { 186, 59 }, { 187, 60 }, { 188, 61 }, { 189, 58 }, { 193, 56 }, { 195, 64 }, { 206, 93 }, { 207, 94 },
        { 208, 95 }, { 209, 96 },
    };

    for (ULONG i = 0; i < sizeof(pairs) / sizeof(pairs[0]); i++)
    {
        rsMap[pairs[i][0]] = pairs[i][1];
    }
}

static ULONG BlendValue(DWORD v)
{
    if (v == D3DBLEND_BLENDFACTOR) return 12;
    if (v == D3DBLEND_INVBLENDFACTOR) return 13;
    return v >= 1 && v <= 11 ? v : 2;
}

static ULONG TopValue(DWORD v)
{
    static const BYTE map[27] = { 0, 1, 2, 3, 4, 12, 13, 5, 6, 17, 7, 18, 9, 8, 11, 16, 10, 19, 20, 21, 22, 23, 14, 24, 15, 25, 26 };
    return v < 27 ? map[v] : 4;
}

static ULONG ArgValue(DWORD v)
{
    static const BYTE map[8] = { 3, 2, 4, 1, 5, 2, 1, 2 };
    return map[v & 7] | (v & 0x30);
}

// ============================================================
// цепочка обмена (для GetSwapChain)
// ============================================================

class SwapChain : public IDirect3DSwapChain9
{
public:
    LONG refs;
    Device* dev;

    void Destroy() {}

    UNKNOWN_METHODS(IDirect3DSwapChain9)
    STDMETHOD(Present)(CONST RECT* src, CONST RECT* dst, HWND wnd, CONST RGNDATA* dirty, DWORD flags);
    STDMETHOD(GetFrontBufferData)(IDirect3DSurface9* dest);
    STDMETHOD(GetBackBuffer)(UINT index, D3DBACKBUFFER_TYPE type, IDirect3DSurface9** out);
    STDMETHOD(GetRasterStatus)(D3DRASTER_STATUS* rs);
    STDMETHOD(GetDisplayMode)(D3DDISPLAYMODE* mode);
    STDMETHOD(GetDevice)(IDirect3DDevice9** out);
    STDMETHOD(GetPresentParameters)(D3DPRESENT_PARAMETERS* pp);
};

// ============================================================
// устройство
// ============================================================

class Device : public IDirect3DDevice9
{
public:
    LONG refs;
    Direct3D* d3d;
    ULONG cid;
    HWND focus;
    DWORD behavior;
    D3DPRESENT_PARAMETERS pp;
    bool changedMode;
    Surface* back;          // задний буфер (цель 0 по умолчанию)
    Surface* depth;         // автоматическая глубина
    Surface* target;        // текущая цель 0
    Surface* zs;            // текущая глубина
    SwapChain* chain;
    Surface* scaled;        // для Present с растяжением
    State st;
    bool recording;
    StateBlock* rec;
    VertexBuffer* upVb;     // для Draw*UP
    IndexBuffer* upIb;
    ULONG upVbPos, upIbPos;
    VertexDecl* fvfDecls[32];
    ULONG fvfCount;
    bool inScene;
    ULONG frames, draws;
    void DumpDraw(D3DPRIMITIVETYPE prim, UINT count, bool indexed);
    BOOL softwareVp;
    float npatch;
    D3DLIGHT9 lights[8];
    BOOL lightOn[8];
    D3DCLIPSTATUS9 clipStatus;
    UINT palette;

    HRESULT Init(Direct3D* parent, HWND focusWindow, DWORD flags, D3DPRESENT_PARAMETERS* params);
    void Destroy();
    HRESULT MakeBuffers();
    void FreeBuffers();
    void SendDefaults();
    void SendAll();
    void SendRs(DWORD state, DWORD value);
    void SendTss(DWORD stage, DWORD type, DWORD value);
    void SendSs(DWORD sampler, DWORD type, DWORD value);
    void SendTexture(DWORD sampler);
    void SendTransform(ULONG index);
    void SendViewport();
    void SendTargets();
    void SendShader(ULONG type);
    void SendConstF(ULONG type, ULONG reg, ULONG count);
    void SendConstI(ULONG type, ULONG reg, ULONG count);
    void SendConstB(ULONG type, ULONG reg, ULONG count);
    VertexDecl* DeclFor(DWORD fvf);
    HRESULT Draw(D3DPRIMITIVETYPE prim, UINT count, bool indexed, ULONG isid, ULONG ioffset, ULONG iwidth, INT bias);
    HRESULT DoPresent(CONST RECT* src, CONST RECT* dst, HWND wnd);
    State& W() { return recording ? rec->s : st; }
    void Mark(const void* field, ULONG bytes) { if (recording) rec->mask.Set(field, bytes, &rec->s); }
    static ULONG TransformIndex(D3DTRANSFORMSTATETYPE t);
    void SetRef(IUnknown** slot, IUnknown* p);

    UNKNOWN_METHODS(IDirect3DDevice9)

    STDMETHOD(TestCooperativeLevel)() { return D3D_OK; }
    STDMETHOD_(UINT, GetAvailableTextureMem)();
    STDMETHOD(EvictManagedResources)() { return D3D_OK; }
    STDMETHOD(GetDirect3D)(IDirect3D9** out)
    {
        if (!out) return D3DERR_INVALIDCALL;
        *out = d3d;
        d3d->AddRef();
        return D3D_OK;
    }
    STDMETHOD(GetDeviceCaps)(D3DCAPS9* caps)
    {
        if (!caps) return D3DERR_INVALIDCALL;
        FillCaps(caps);
        return D3D_OK;
    }
    STDMETHOD(GetDisplayMode)(UINT, D3DDISPLAYMODE* mode) { return d3d->GetAdapterDisplayMode(0, mode); }
    STDMETHOD(GetCreationParameters)(D3DDEVICE_CREATION_PARAMETERS* p)
    {
        if (!p) return D3DERR_INVALIDCALL;
        p->AdapterOrdinal = 0;
        p->DeviceType = D3DDEVTYPE_HAL;
        p->hFocusWindow = focus;
        p->BehaviorFlags = behavior;
        return D3D_OK;
    }
    STDMETHOD(SetCursorProperties)(UINT, UINT, IDirect3DSurface9*) { return D3D_OK; }
    STDMETHOD_(void, SetCursorPosition)(int x, int y, DWORD) { SetCursorPos(x, y); }
    STDMETHOD_(BOOL, ShowCursor)(BOOL show) { return ::ShowCursor(show) >= 0; }
    STDMETHOD(CreateAdditionalSwapChain)(D3DPRESENT_PARAMETERS*, IDirect3DSwapChain9**) { return D3DERR_NOTAVAILABLE; }
    STDMETHOD(GetSwapChain)(UINT index, IDirect3DSwapChain9** out)
    {
        if (index || !out) return D3DERR_INVALIDCALL;
        *out = chain;
        chain->AddRef();
        return D3D_OK;
    }
    STDMETHOD_(UINT, GetNumberOfSwapChains)() { return 1; }
    STDMETHOD(Reset)(D3DPRESENT_PARAMETERS* params);
    STDMETHOD(Present)(CONST RECT* src, CONST RECT* dst, HWND wnd, CONST RGNDATA*) { return DoPresent(src, dst, wnd); }
    STDMETHOD(GetBackBuffer)(UINT chainIndex, UINT index, D3DBACKBUFFER_TYPE, IDirect3DSurface9** out)
    {
        if (chainIndex || index || !out) return D3DERR_INVALIDCALL;
        *out = back;
        back->AddRef();
        return D3D_OK;
    }
    STDMETHOD(GetRasterStatus)(UINT, D3DRASTER_STATUS* rs)
    {
        if (!rs) return D3DERR_INVALIDCALL;
        rs->InVBlank = TRUE;
        rs->ScanLine = 0;
        return D3D_OK;
    }
    STDMETHOD(SetDialogBoxMode)(BOOL) { return D3D_OK; }
    STDMETHOD_(void, SetGammaRamp)(UINT, DWORD, CONST D3DGAMMARAMP*) {}
    STDMETHOD_(void, GetGammaRamp)(UINT, D3DGAMMARAMP* ramp)
    {
        if (ramp)
        {
            for (int i = 0; i < 256; i++)
            {
                ramp->red[i] = ramp->green[i] = ramp->blue[i] = (WORD)(i * 257);
            }
        }
    }
    STDMETHOD(CreateTexture)(UINT w, UINT h, UINT levels, DWORD usage, D3DFORMAT f, D3DPOOL pool, IDirect3DTexture9** out, HANDLE*);
    STDMETHOD(CreateVolumeTexture)(UINT, UINT, UINT, UINT, DWORD, D3DFORMAT, D3DPOOL, IDirect3DVolumeTexture9**, HANDLE*) { return D3DERR_NOTAVAILABLE; }
    STDMETHOD(CreateCubeTexture)(UINT edge, UINT levels, DWORD usage, D3DFORMAT f, D3DPOOL pool, IDirect3DCubeTexture9** out, HANDLE*);
    STDMETHOD(CreateVertexBuffer)(UINT bytes, DWORD usage, DWORD fvf, D3DPOOL pool, IDirect3DVertexBuffer9** out, HANDLE*)
    {
        if (!out || !bytes) return D3DERR_INVALIDCALL;
        VertexBuffer* vb = new VertexBuffer(this, bytes, usage, fvf, pool);
        if (!vb->mem) { delete vb; return E_OUTOFMEMORY; }
        *out = vb;
        return D3D_OK;
    }
    STDMETHOD(CreateIndexBuffer)(UINT bytes, DWORD usage, D3DFORMAT f, D3DPOOL pool, IDirect3DIndexBuffer9** out, HANDLE*)
    {
        if (!out || !bytes || (f != D3DFMT_INDEX16 && f != D3DFMT_INDEX32)) return D3DERR_INVALIDCALL;
        IndexBuffer* ib = new IndexBuffer(this, bytes, usage, f, pool);
        if (!ib->mem) { delete ib; return E_OUTOFMEMORY; }
        *out = ib;
        return D3D_OK;
    }
    Surface* NewSurface(ULONG w, ULONG h, D3DFORMAT f, DWORD usage, D3DPOOL pool, bool onCard, bool lockable);
    STDMETHOD(CreateRenderTarget)(UINT w, UINT h, D3DFORMAT f, D3DMULTISAMPLE_TYPE, DWORD, BOOL lockable, IDirect3DSurface9** out, HANDLE*)
    {
        if (!out || !SvgaFormat(f)) return D3DERR_INVALIDCALL;
        *out = NewSurface(w, h, f, D3DUSAGE_RENDERTARGET, D3DPOOL_DEFAULT, true, lockable != FALSE);
        return D3D_OK;
    }
    STDMETHOD(CreateDepthStencilSurface)(UINT w, UINT h, D3DFORMAT f, D3DMULTISAMPLE_TYPE, DWORD, BOOL, IDirect3DSurface9** out, HANDLE*)
    {
        if (!out || !IsDepth(f)) return D3DERR_INVALIDCALL;
        *out = NewSurface(w, h, f, D3DUSAGE_DEPTHSTENCIL, D3DPOOL_DEFAULT, true, false);
        return D3D_OK;
    }
    STDMETHOD(UpdateSurface)(IDirect3DSurface9* src, CONST RECT* srcRect, IDirect3DSurface9* dst, CONST POINT* at);
    STDMETHOD(UpdateTexture)(IDirect3DBaseTexture9* src, IDirect3DBaseTexture9* dst);
    STDMETHOD(GetRenderTargetData)(IDirect3DSurface9* rt, IDirect3DSurface9* dst);
    STDMETHOD(GetFrontBufferData)(UINT, IDirect3DSurface9*) { return D3DERR_NOTAVAILABLE; }
    STDMETHOD(StretchRect)(IDirect3DSurface9* src, CONST RECT* sr, IDirect3DSurface9* dst, CONST RECT* dr, D3DTEXTUREFILTERTYPE filter);
    STDMETHOD(ColorFill)(IDirect3DSurface9* s, CONST RECT* r, D3DCOLOR color);
    STDMETHOD(CreateOffscreenPlainSurface)(UINT w, UINT h, D3DFORMAT f, D3DPOOL pool, IDirect3DSurface9** out, HANDLE*)
    {
        if (!out || !SvgaFormat(f)) return D3DERR_INVALIDCALL;
        *out = NewSurface(w, h, f, 0, pool, pool == D3DPOOL_DEFAULT, true);
        return D3D_OK;
    }
    STDMETHOD(SetRenderTarget)(DWORD index, IDirect3DSurface9* s);
    STDMETHOD(GetRenderTarget)(DWORD index, IDirect3DSurface9** out)
    {
        if (!out) return D3DERR_INVALIDCALL;
        if (index || !target) { *out = NULL; return index ? D3DERR_NOTFOUND : D3DERR_INVALIDCALL; }
        *out = target;
        target->AddRef();
        return D3D_OK;
    }
    STDMETHOD(SetDepthStencilSurface)(IDirect3DSurface9* s);
    STDMETHOD(GetDepthStencilSurface)(IDirect3DSurface9** out)
    {
        if (!out) return D3DERR_INVALIDCALL;
        *out = zs;
        if (!zs) return D3DERR_NOTFOUND;
        zs->AddRef();
        return D3D_OK;
    }
    STDMETHOD(BeginScene)() { inScene = true; return D3D_OK; }
    STDMETHOD(EndScene)() { inScene = false; return D3D_OK; }
    STDMETHOD(Clear)(DWORD count, CONST D3DRECT* rects, DWORD flags, D3DCOLOR color, float z, DWORD stencil);
    STDMETHOD(SetTransform)(D3DTRANSFORMSTATETYPE t, CONST D3DMATRIX* m)
    {
        ULONG i = TransformIndex(t);
        if (!m) return D3DERR_INVALIDCALL;
        if (i >= NumTransforms) return D3D_OK;
        W().tr[i] = *m;
        Mark(&W().tr[i], sizeof(D3DMATRIX));
        if (!recording) SendTransform(i);
        return D3D_OK;
    }
    STDMETHOD(GetTransform)(D3DTRANSFORMSTATETYPE t, D3DMATRIX* m)
    {
        ULONG i = TransformIndex(t);
        if (!m) return D3DERR_INVALIDCALL;
        if (i >= NumTransforms) { memset(m, 0, sizeof(*m)); m->_11 = m->_22 = m->_33 = m->_44 = 1.0f; return D3D_OK; }
        *m = st.tr[i];
        return D3D_OK;
    }
    STDMETHOD(MultiplyTransform)(D3DTRANSFORMSTATETYPE t, CONST D3DMATRIX* m)
    {
        ULONG i = TransformIndex(t);
        if (!m) return D3DERR_INVALIDCALL;
        if (i >= NumTransforms) return D3D_OK;
        D3DMATRIX a = st.tr[i], r;
        for (int y = 0; y < 4; y++)
            for (int x = 0; x < 4; x++)
                r.m[y][x] = a.m[y][0] * m->m[0][x] + a.m[y][1] * m->m[1][x] + a.m[y][2] * m->m[2][x] + a.m[y][3] * m->m[3][x];
        return SetTransform(t, &r);
    }
    STDMETHOD(SetViewport)(CONST D3DVIEWPORT9* vp)
    {
        if (!vp) return D3DERR_INVALIDCALL;
        W().vp = *vp;
        Mark(&W().vp, sizeof(D3DVIEWPORT9));
        if (!recording) SendViewport();
        return D3D_OK;
    }
    STDMETHOD(GetViewport)(D3DVIEWPORT9* vp)
    {
        if (!vp) return D3DERR_INVALIDCALL;
        *vp = st.vp;
        return D3D_OK;
    }
    STDMETHOD(SetMaterial)(CONST D3DMATERIAL9* m)
    {
        if (!m) return D3DERR_INVALIDCALL;
        W().material = *m;
        Mark(&W().material, sizeof(D3DMATERIAL9));
        return D3D_OK;
    }
    STDMETHOD(GetMaterial)(D3DMATERIAL9* m)
    {
        if (!m) return D3DERR_INVALIDCALL;
        *m = st.material;
        return D3D_OK;
    }
    STDMETHOD(SetLight)(DWORD i, CONST D3DLIGHT9* l)
    {
        if (!l) return D3DERR_INVALIDCALL;
        if (i < 8) lights[i] = *l;
        return D3D_OK;
    }
    STDMETHOD(GetLight)(DWORD i, D3DLIGHT9* l)
    {
        if (!l || i >= 8) return D3DERR_INVALIDCALL;
        *l = lights[i];
        return D3D_OK;
    }
    STDMETHOD(LightEnable)(DWORD i, BOOL on)
    {
        if (i < 8) lightOn[i] = on;
        return D3D_OK;
    }
    STDMETHOD(GetLightEnable)(DWORD i, BOOL* on)
    {
        if (!on || i >= 8) return D3DERR_INVALIDCALL;
        *on = lightOn[i] ? 128 : FALSE;
        return D3D_OK;
    }
    STDMETHOD(SetClipPlane)(DWORD i, CONST float* p)
    {
        if (!p || i >= 6) return D3DERR_INVALIDCALL;
        for (int k = 0; k < 4; k++) W().clip[i][k] = p[k];
        Mark(&W().clip[i], 16);
        return D3D_OK;
    }
    STDMETHOD(GetClipPlane)(DWORD i, float* p)
    {
        if (!p || i >= 6) return D3DERR_INVALIDCALL;
        for (int k = 0; k < 4; k++) p[k] = st.clip[i][k];
        return D3D_OK;
    }
    STDMETHOD(SetRenderState)(D3DRENDERSTATETYPE s, DWORD v)
    {
        if ((ULONG)s >= 256) return D3D_OK;
        if (s == D3DRS_SRGBWRITEENABLE && v) stats[StSrgbWrite]++;
        if (s == D3DRS_CLIPPLANEENABLE && v) stats[StClipPlane]++;
        W().rs[s] = v;
        Mark(&W().rs[s], 4);
        if (!recording) SendRs(s, v);
        return D3D_OK;
    }
    STDMETHOD(GetRenderState)(D3DRENDERSTATETYPE s, DWORD* v)
    {
        if (!v || (ULONG)s >= 256) return D3DERR_INVALIDCALL;
        *v = st.rs[s];
        return D3D_OK;
    }
    STDMETHOD(CreateStateBlock)(D3DSTATEBLOCKTYPE type, IDirect3DStateBlock9** out);
    STDMETHOD(BeginStateBlock)();
    STDMETHOD(EndStateBlock)(IDirect3DStateBlock9** out);
    STDMETHOD(SetClipStatus)(CONST D3DCLIPSTATUS9* c)
    {
        if (!c) return D3DERR_INVALIDCALL;
        clipStatus = *c;
        return D3D_OK;
    }
    STDMETHOD(GetClipStatus)(D3DCLIPSTATUS9* c)
    {
        if (!c) return D3DERR_INVALIDCALL;
        *c = clipStatus;
        return D3D_OK;
    }
    STDMETHOD(GetTexture)(DWORD stage, IDirect3DBaseTexture9** out)
    {
        ULONG s = stage >= D3DDMAPSAMPLER ? stage - D3DVERTEXTEXTURESAMPLER0 + 16 : stage;
        if (!out) return D3DERR_INVALIDCALL;
        *out = s < MaxSamplers ? st.tex[s] : NULL;
        if (*out) (*out)->AddRef();
        return D3D_OK;
    }
    STDMETHOD(SetTexture)(DWORD stage, IDirect3DBaseTexture9* t)
    {
        if (stage >= MaxSamplers) return D3D_OK;
        SetRef((IUnknown**)&W().tex[stage], t);
        Mark(&W().tex[stage], sizeof(void*));
        if (!recording) SendTexture(stage);
        return D3D_OK;
    }
    STDMETHOD(GetTextureStageState)(DWORD stage, D3DTEXTURESTAGESTATETYPE type, DWORD* v)
    {
        if (!v || stage >= MaxStages || (ULONG)type >= 33) return D3DERR_INVALIDCALL;
        *v = st.tss[stage][type];
        return D3D_OK;
    }
    STDMETHOD(SetTextureStageState)(DWORD stage, D3DTEXTURESTAGESTATETYPE type, DWORD v)
    {
        if (stage >= MaxStages || (ULONG)type >= 33) return D3D_OK;
        W().tss[stage][type] = v;
        Mark(&W().tss[stage][type], 4);
        if (!recording) SendTss(stage, type, v);
        return D3D_OK;
    }
    STDMETHOD(GetSamplerState)(DWORD sampler, D3DSAMPLERSTATETYPE type, DWORD* v)
    {
        if (!v || sampler >= MaxSamplers || (ULONG)type >= 14) return D3DERR_INVALIDCALL;
        *v = st.ss[sampler][type];
        return D3D_OK;
    }
    STDMETHOD(SetSamplerState)(DWORD sampler, D3DSAMPLERSTATETYPE type, DWORD v)
    {
        if (sampler >= MaxSamplers || (ULONG)type >= 14) return D3D_OK;
        if (type == D3DSAMP_SRGBTEXTURE && v) stats[StSrgbTexture]++;
        W().ss[sampler][type] = v;
        Mark(&W().ss[sampler][type], 4);
        if (!recording) SendSs(sampler, type, v);
        return D3D_OK;
    }
    STDMETHOD(ValidateDevice)(DWORD* passes)
    {
        if (passes) *passes = 1;
        return D3D_OK;
    }
    STDMETHOD(SetPaletteEntries)(UINT, CONST PALETTEENTRY*) { return D3D_OK; }
    STDMETHOD(GetPaletteEntries)(UINT, PALETTEENTRY*) { return D3DERR_INVALIDCALL; }
    STDMETHOD(SetCurrentTexturePalette)(UINT p) { palette = p; return D3D_OK; }
    STDMETHOD(GetCurrentTexturePalette)(UINT* p) { if (!p) return D3DERR_INVALIDCALL; *p = palette; return D3D_OK; }
    STDMETHOD(SetScissorRect)(CONST RECT* r)
    {
        if (!r) return D3DERR_INVALIDCALL;
        W().scissor = *r;
        Mark(&W().scissor, sizeof(RECT));
        if (!recording)
        {
            ULONG b[5] = { cid, (ULONG)r->left, (ULONG)r->top, (ULONG)(r->right - r->left), (ULONG)(r->bottom - r->top) };
            Gpu::Cmd3d(1064, b, 5);
        }
        return D3D_OK;
    }
    STDMETHOD(GetScissorRect)(RECT* r)
    {
        if (!r) return D3DERR_INVALIDCALL;
        *r = st.scissor;
        return D3D_OK;
    }
    STDMETHOD(SetSoftwareVertexProcessing)(BOOL s) { softwareVp = s; return D3D_OK; }
    STDMETHOD_(BOOL, GetSoftwareVertexProcessing)() { return softwareVp; }
    STDMETHOD(SetNPatchMode)(float n) { npatch = n; return D3D_OK; }
    STDMETHOD_(float, GetNPatchMode)() { return npatch; }
    STDMETHOD(DrawPrimitive)(D3DPRIMITIVETYPE prim, UINT start, UINT count)
    {
        return Draw(prim, count, false, 0, 0, 0, (INT)start);
    }
    STDMETHOD(DrawIndexedPrimitive)(D3DPRIMITIVETYPE prim, INT base, UINT, UINT, UINT start, UINT count)
    {
        IndexBuffer* ib = st.ib;
        if (!ib) { stats[StDrawNoIb]++; return D3DERR_INVALIDCALL; }
        ULONG width = ib->format == D3DFMT_INDEX32 ? 4 : 2;
        return Draw(prim, count, true, ib->sid, start * width, width, base);
    }
    STDMETHOD(DrawPrimitiveUP)(D3DPRIMITIVETYPE prim, UINT count, CONST void* data, UINT stride);
    STDMETHOD(DrawIndexedPrimitiveUP)(D3DPRIMITIVETYPE prim, UINT minIndex, UINT numVertices, UINT count, CONST void* indices,
        D3DFORMAT ifmt, CONST void* data, UINT stride);
    STDMETHOD(ProcessVertices)(UINT, UINT, UINT, IDirect3DVertexBuffer9*, IDirect3DVertexDeclaration9*, DWORD) { return D3DERR_INVALIDCALL; }
    STDMETHOD(CreateVertexDeclaration)(CONST D3DVERTEXELEMENT9* e, IDirect3DVertexDeclaration9** out);
    STDMETHOD(SetVertexDeclaration)(IDirect3DVertexDeclaration9* d)
    {
        SetRef((IUnknown**)&W().decl, d);
        Mark(&W().decl, sizeof(void*));
        W().fvf = d ? ((VertexDecl*)d)->fvf : 0;
        Mark(&W().fvf, 4);
        return D3D_OK;
    }
    STDMETHOD(GetVertexDeclaration)(IDirect3DVertexDeclaration9** out)
    {
        if (!out) return D3DERR_INVALIDCALL;
        *out = st.decl;
        if (st.decl) st.decl->AddRef();
        return D3D_OK;
    }
    STDMETHOD(SetFVF)(DWORD fvf)
    {
        if (fvf == 0) return D3D_OK;
        VertexDecl* d = DeclFor(fvf);
        if (!d) return D3DERR_INVALIDCALL;
        SetRef((IUnknown**)&W().decl, d);
        Mark(&W().decl, sizeof(void*));
        W().fvf = fvf;
        Mark(&W().fvf, 4);
        return D3D_OK;
    }
    STDMETHOD(GetFVF)(DWORD* fvf)
    {
        if (!fvf) return D3DERR_INVALIDCALL;
        *fvf = st.fvf;
        return D3D_OK;
    }
    HRESULT NewShader(CONST DWORD* code, ULONG type, Shader** out);
    STDMETHOD(CreateVertexShader)(CONST DWORD* code, IDirect3DVertexShader9** out)
    {
        return NewShader(code, 1, (Shader**)out);
    }
    STDMETHOD(SetVertexShader)(IDirect3DVertexShader9* s)
    {
        SetRef((IUnknown**)&W().vs, s);
        Mark(&W().vs, sizeof(void*));
        if (!recording) SendShader(1);
        return D3D_OK;
    }
    STDMETHOD(GetVertexShader)(IDirect3DVertexShader9** out)
    {
        if (!out) return D3DERR_INVALIDCALL;
        *out = st.vs;
        if (st.vs) st.vs->AddRef();
        return D3D_OK;
    }
    STDMETHOD(SetVertexShaderConstantF)(UINT reg, CONST float* v, UINT count)
    {
        if (!v || reg + count > VsConsts) return D3DERR_INVALIDCALL;
        memcpy(W().vsF[reg], v, count * 16);
        Mark(W().vsF[reg], count * 16);
        if (!recording) SendConstF(1, reg, count);
        return D3D_OK;
    }
    STDMETHOD(GetVertexShaderConstantF)(UINT reg, float* v, UINT count)
    {
        if (!v || reg + count > VsConsts) return D3DERR_INVALIDCALL;
        memcpy(v, st.vsF[reg], count * 16);
        return D3D_OK;
    }
    STDMETHOD(SetVertexShaderConstantI)(UINT reg, CONST int* v, UINT count)
    {
        if (!v || reg + count > 16) return D3DERR_INVALIDCALL;
        memcpy(W().vsI[reg], v, count * 16);
        Mark(W().vsI[reg], count * 16);
        if (!recording) SendConstI(1, reg, count);
        return D3D_OK;
    }
    STDMETHOD(GetVertexShaderConstantI)(UINT reg, int* v, UINT count)
    {
        if (!v || reg + count > 16) return D3DERR_INVALIDCALL;
        memcpy(v, st.vsI[reg], count * 16);
        return D3D_OK;
    }
    STDMETHOD(SetVertexShaderConstantB)(UINT reg, CONST BOOL* v, UINT count)
    {
        if (!v || reg + count > 16) return D3DERR_INVALIDCALL;
        memcpy(&W().vsB[reg], v, count * 4);
        Mark(&W().vsB[reg], count * 4);
        if (!recording) SendConstB(1, reg, count);
        return D3D_OK;
    }
    STDMETHOD(GetVertexShaderConstantB)(UINT reg, BOOL* v, UINT count)
    {
        if (!v || reg + count > 16) return D3DERR_INVALIDCALL;
        memcpy(v, &st.vsB[reg], count * 4);
        return D3D_OK;
    }
    STDMETHOD(SetStreamSource)(UINT i, IDirect3DVertexBuffer9* vb, UINT offset, UINT stride)
    {
        if (i >= NumStreams) return D3DERR_INVALIDCALL;
        SetRef((IUnknown**)&W().stream[i].vb, vb);
        W().stream[i].offset = offset;
        W().stream[i].stride = stride;
        Mark(&W().stream[i], sizeof(Stream));
        return D3D_OK;
    }
    STDMETHOD(GetStreamSource)(UINT i, IDirect3DVertexBuffer9** vb, UINT* offset, UINT* stride)
    {
        if (i >= NumStreams || !vb || !offset || !stride) return D3DERR_INVALIDCALL;
        *vb = st.stream[i].vb;
        if (*vb) (*vb)->AddRef();
        *offset = st.stream[i].offset;
        *stride = st.stream[i].stride;
        return D3D_OK;
    }
    STDMETHOD(SetStreamSourceFreq)(UINT i, UINT f)
    {
        if (i >= NumStreams) return D3DERR_INVALIDCALL;
        W().stream[i].freq = f;
        return D3D_OK;
    }
    STDMETHOD(GetStreamSourceFreq)(UINT i, UINT* f)
    {
        if (i >= NumStreams || !f) return D3DERR_INVALIDCALL;
        *f = st.stream[i].freq ? st.stream[i].freq : 1;
        return D3D_OK;
    }
    STDMETHOD(SetIndices)(IDirect3DIndexBuffer9* ib)
    {
        SetRef((IUnknown**)&W().ib, ib);
        Mark(&W().ib, sizeof(void*));
        return D3D_OK;
    }
    STDMETHOD(GetIndices)(IDirect3DIndexBuffer9** out)
    {
        if (!out) return D3DERR_INVALIDCALL;
        *out = st.ib;
        if (st.ib) st.ib->AddRef();
        return D3D_OK;
    }
    STDMETHOD(CreatePixelShader)(CONST DWORD* code, IDirect3DPixelShader9** out)
    {
        return NewShader(code, 2, (Shader**)out);
    }
    STDMETHOD(SetPixelShader)(IDirect3DPixelShader9* s)
    {
        SetRef((IUnknown**)&W().ps, s);
        Mark(&W().ps, sizeof(void*));
        if (!recording) SendShader(2);
        return D3D_OK;
    }
    STDMETHOD(GetPixelShader)(IDirect3DPixelShader9** out)
    {
        if (!out) return D3DERR_INVALIDCALL;
        *out = (IDirect3DPixelShader9*)st.ps;
        if (st.ps) st.ps->AddRef();
        return D3D_OK;
    }
    STDMETHOD(SetPixelShaderConstantF)(UINT reg, CONST float* v, UINT count)
    {
        if (!v || reg + count > PsConsts) return D3DERR_INVALIDCALL;
        memcpy(W().psF[reg], v, count * 16);
        Mark(W().psF[reg], count * 16);
        if (!recording) SendConstF(2, reg, count);
        return D3D_OK;
    }
    STDMETHOD(GetPixelShaderConstantF)(UINT reg, float* v, UINT count)
    {
        if (!v || reg + count > PsConsts) return D3DERR_INVALIDCALL;
        memcpy(v, st.psF[reg], count * 16);
        return D3D_OK;
    }
    STDMETHOD(SetPixelShaderConstantI)(UINT reg, CONST int* v, UINT count)
    {
        if (!v || reg + count > 16) return D3DERR_INVALIDCALL;
        memcpy(W().psI[reg], v, count * 16);
        Mark(W().psI[reg], count * 16);
        if (!recording) SendConstI(2, reg, count);
        return D3D_OK;
    }
    STDMETHOD(GetPixelShaderConstantI)(UINT reg, int* v, UINT count)
    {
        if (!v || reg + count > 16) return D3DERR_INVALIDCALL;
        memcpy(v, st.psI[reg], count * 16);
        return D3D_OK;
    }
    STDMETHOD(SetPixelShaderConstantB)(UINT reg, CONST BOOL* v, UINT count)
    {
        if (!v || reg + count > 16) return D3DERR_INVALIDCALL;
        memcpy(&W().psB[reg], v, count * 4);
        Mark(&W().psB[reg], count * 4);
        if (!recording) SendConstB(2, reg, count);
        return D3D_OK;
    }
    STDMETHOD(GetPixelShaderConstantB)(UINT reg, BOOL* v, UINT count)
    {
        if (!v || reg + count > 16) return D3DERR_INVALIDCALL;
        memcpy(v, &st.psB[reg], count * 4);
        return D3D_OK;
    }
    STDMETHOD(DrawRectPatch)(UINT, CONST float*, CONST D3DRECTPATCH_INFO*) { return D3DERR_INVALIDCALL; }
    STDMETHOD(DrawTriPatch)(UINT, CONST float*, CONST D3DTRIPATCH_INFO*) { return D3DERR_INVALIDCALL; }
    STDMETHOD(DeletePatch)(UINT) { return D3D_OK; }
    STDMETHOD(CreateQuery)(D3DQUERYTYPE type, IDirect3DQuery9** out)
    {
        if (type != D3DQUERYTYPE_EVENT && type != D3DQUERYTYPE_OCCLUSION && type != D3DQUERYTYPE_TIMESTAMP &&
            type != D3DQUERYTYPE_TIMESTAMPDISJOINT && type != D3DQUERYTYPE_TIMESTAMPFREQ)
        {
            return D3DERR_NOTAVAILABLE;
        }

        if (!out) return D3D_OK;     // проверка поддержки

        stats[StQuery]++;

        Query* q = new Query();
        q->refs = 1;
        q->dev = this;
        q->type = type;
        *out = q;
        return D3D_OK;
    }
};

// ---- GetDevice у ресурсов ----

#define GETDEVICE_IMPL(Class) \
    HRESULT Class::GetDevice(IDirect3DDevice9** out) \
    { \
        if (!out) return D3DERR_INVALIDCALL; \
        *out = dev; \
        dev->AddRef(); \
        return D3D_OK; \
    }

GETDEVICE_IMPL(VertexBuffer)
GETDEVICE_IMPL(IndexBuffer)
GETDEVICE_IMPL(Surface)
GETDEVICE_IMPL(VertexDecl)
GETDEVICE_IMPL(Shader)
GETDEVICE_IMPL(Query)
GETDEVICE_IMPL(StateBlock)
GETDEVICE_IMPL(SwapChain)

HRESULT Texture::GetDevice(IDirect3DDevice9** out)
{
    if (!out) return D3DERR_INVALIDCALL;
    *out = t.dev;
    t.dev->AddRef();
    return D3D_OK;
}

HRESULT CubeTexture::GetDevice(IDirect3DDevice9** out)
{
    if (!out) return D3DERR_INVALIDCALL;
    *out = t.dev;
    t.dev->AddRef();
    return D3D_OK;
}

// ============================================================
// буферы
// ============================================================

VertexBuffer::VertexBuffer(Device* d, ULONG bytes, DWORD use, DWORD f, D3DPOOL p)
{
    refs = 1;
    dev = d;
    size = bytes;
    usage = use;
    fvf = f;
    pool = p;
    mem = (BYTE*)Alloc(bytes);
    sid = Gpu::NewSid();
    Gpu::Define(sid, 1u << 4, 37, 1, 1, bytes, 1);
}

void VertexBuffer::Destroy()
{
    Gpu::Destroy(sid);
    Free(mem);
    mem = NULL;
}

void VertexBuffer::Upload()
{
    if (dirtyHi > dirtyLo)
    {
        Gpu::UploadBuffer(sid, dirtyLo, mem + dirtyLo, dirtyHi - dirtyLo);
    }

    dirtyLo = dirtyHi = 0;
}

IndexBuffer::IndexBuffer(Device* d, ULONG bytes, DWORD use, D3DFORMAT f, D3DPOOL p)
{
    refs = 1;
    dev = d;
    size = bytes;
    usage = use;
    format = f;
    pool = p;
    mem = (BYTE*)Alloc(bytes);
    sid = Gpu::NewSid();
    Gpu::Define(sid, 1u << 3, 37, 1, 1, bytes, 1);
}

void IndexBuffer::Destroy()
{
    Gpu::Destroy(sid);
    Free(mem);
    mem = NULL;
}

void IndexBuffer::Upload()
{
    if (dirtyHi > dirtyLo)
    {
        Gpu::UploadBuffer(sid, dirtyLo, mem + dirtyLo, dirtyHi - dirtyLo);
    }

    dirtyLo = dirtyHi = 0;
}

// ============================================================
// текстуры
// ============================================================

// учёт видеопамяти для ресурсов D3DPOOL_DEFAULT. Игры (Source/HL2 — замер при старте) создают текстуры 256x256,
// пока CreateTexture не скажет «нет места», — без отказа это бесконечный цикл
static const ULONG VramBudget = 256u << 20;
static volatile LONG vramUsed;

HRESULT TexCore::Init(Device* d, ULONG width, ULONG height, ULONG lev, ULONG fc, DWORD use, D3DFORMAT f, D3DPOOL p)
{
    dev = d;
    vbytes = 0;
    lv = NULL;
    surf = NULL;
    sid = 0;
    faces = 0;
    levels = 0;
    w = width;
    h = height;
    faces = fc;
    format = f;
    usage = use;
    pool = p;
    autoFilter = D3DTEXF_LINEAR;

    ULONG maxLevels = 1;

    while ((width >> maxLevels) || (height >> maxLevels))
    {
        maxLevels++;
    }

    levels = lev == 0 || lev > maxLevels ? maxLevels : lev;

    if (use & D3DUSAGE_AUTOGENMIPMAP)
    {
        levels = 1;
    }

    if (p == D3DPOOL_DEFAULT)
    {
        ULONGLONG bytes = 0;

        for (ULONG i = 0; i < levels; i++)
        {
            ULONG pitch, rows;
            Layout(f, (width >> i) ? (width >> i) : 1, (height >> i) ? (height >> i) : 1, &pitch, &rows);
            // без CRT: 64-битное умножение — только __emulu (32x32), грани — сложением
            ULONGLONG one = __emulu(pitch, rows);

            for (ULONG k = 0; k < fc; k++)
            {
                bytes += one;
            }
        }

        if (bytes > VramBudget || (ULONGLONG)vramUsed + bytes > VramBudget)
        {
            faces = 0;
            levels = 0;
            return D3DERR_OUTOFVIDEOMEMORY;
        }

        vbytes = (ULONG)bytes;
        InterlockedExchangeAdd(&vramUsed, (LONG)vbytes);
    }

    lv = (Level*)Alloc(sizeof(Level) * faces * levels);
    surf = (Surface**)Alloc(sizeof(Surface*) * faces * levels);

    for (ULONG fi = 0; fi < faces; fi++)
    {
        for (ULONG i = 0; i < levels; i++)
        {
            Level* l = L(fi, i);
            l->w = (width >> i) ? (width >> i) : 1;
            l->h = (height >> i) ? (height >> i) : 1;
            Layout(f, l->w, l->h, &l->pitch, &l->rows);
        }
    }

    sid = 0;

    if (p != D3DPOOL_SYSTEMMEM && p != D3DPOOL_SCRATCH)
    {
        ULONG flags = (faces == 6 ? 1u : 0u) | (1u << 5);

        if (use & D3DUSAGE_RENDERTARGET) flags |= 1u << 6;
        if (use & D3DUSAGE_DEPTHSTENCIL) flags |= 1u << 7;

        sid = Gpu::NewSid();
        Gpu::Define(sid, flags, SvgaFormat(f), faces, levels, width, height);
    }

    return D3D_OK;
}

void TexCore::Free()
{
    if (vbytes)
    {
        InterlockedExchangeAdd(&vramUsed, -(LONG)vbytes);
        vbytes = 0;
    }

    for (ULONG i = 0; i < faces * levels; i++)
    {
        ::Free(lv[i].mem);

        // текстура умирает только когда ссылок на уровни нет
        delete surf[i];
    }

    ::Free(lv);
    ::Free(surf);
    Gpu::Destroy(sid);
    sid = 0;
}

HRESULT TexCore::Lock(ULONG face, ULONG level, D3DLOCKED_RECT* r, CONST RECT* rect, DWORD flags)
{
    stats[pool == D3DPOOL_DEFAULT ? StLockDefault : pool == D3DPOOL_MANAGED ? StLockManaged : StLockSystem]++;

    if (!r || level >= levels || face >= faces)
    {
        return D3DERR_INVALIDCALL;
    }

    Level* l = L(face, level);

    if (!l->mem)
    {
        l->mem = (BYTE*)Alloc(l->pitch * l->rows);

        if (!l->mem)
        {
            return E_OUTOFMEMORY;
        }

        // цель рисования: сначала прочитать с карты
        if (sid && CanRender())
        {
            Gpu::Download(sid, face, level, l->mem, l->pitch, l->w, l->h, IsDxt(format));
        }
    }
    else if (sid && CanRender() && !(flags & D3DLOCK_DISCARD))
    {
        Gpu::Download(sid, face, level, l->mem, l->pitch, l->w, l->h, IsDxt(format));
    }

    ULONG x = rect ? (ULONG)rect->left : 0, y = rect ? (ULONG)rect->top : 0;

    if (IsDxt(format))
    {
        x /= 4;
        y /= 4;
        r->pBits = l->mem + y * l->pitch + x * (format == D3DFMT_DXT1 ? 8 : 16);
    }
    else
    {
        r->pBits = l->mem + y * l->pitch + x * BytesPerPixel(format);
    }

    r->Pitch = (INT)l->pitch;

    if (!(flags & D3DLOCK_READONLY))
    {
        l->dirty = true;
    }

    return D3D_OK;
}

void TexCore::UploadLevel(ULONG face, ULONG level)
{
    Level* l = L(face, level);

    if (sid && l->mem)
    {
        Gpu::UploadImage(sid, face, level, l->mem, l->pitch, l->w, l->h, IsDxt(format));
    }

    l->dirty = false;
}

HRESULT TexCore::Unlock(ULONG face, ULONG level)
{
    if (level >= levels || face >= faces)
    {
        return D3DERR_INVALIDCALL;
    }

    if (L(face, level)->dirty)
    {
        UploadLevel(face, level);
    }

    return D3D_OK;
}

HRESULT TexCore::Desc(ULONG level, D3DSURFACE_DESC* d)
{
    if (!d || level >= levels)
    {
        return D3DERR_INVALIDCALL;
    }

    d->Format = format;
    d->Type = D3DRTYPE_SURFACE;
    d->Usage = usage;
    d->Pool = pool;
    d->MultiSampleType = D3DMULTISAMPLE_NONE;
    d->MultiSampleQuality = 0;
    d->Width = L(0, level)->w;
    d->Height = L(0, level)->h;
    return D3D_OK;
}

HRESULT TexCore::GetSurface(IUnknown* owner, ULONG face, ULONG level, IDirect3DSurface9** out)
{
    if (!out || level >= levels || face >= faces)
    {
        return D3DERR_INVALIDCALL;
    }

    Surface*& s = surf[face * levels + level];

    if (!s)
    {
        s = new Surface();
        s->refs = 0;
        s->dev = dev;
        s->tex = this;
        s->face = face;
        s->level = level;
        s->owner = owner;
    }

    // AddRef поверхности уровня берёт и ссылку на текстуру
    s->AddRef();
    *out = s;
    return D3D_OK;
}

void Surface::Destroy()
{
    if (tex)
    {
        // уровень текстуры: объект остаётся у текстуры (refs снова 0 — выдаётся заново)
        return;
    }

    if (gdc)
    {
        DeleteDC(gdc);
        DeleteObject(gbmp);
    }

    Gpu::Destroy(sid);
    ::Free(mem);
}

HRESULT Surface::GetDesc(D3DSURFACE_DESC* d)
{
    if (!d)
    {
        return D3DERR_INVALIDCALL;
    }

    if (tex)
    {
        HRESULT hr = tex->Desc(level, d);
        return hr;
    }

    d->Format = format;
    d->Type = D3DRTYPE_SURFACE;
    d->Usage = usage;
    d->Pool = pool;
    d->MultiSampleType = D3DMULTISAMPLE_NONE;
    d->MultiSampleQuality = 0;
    d->Width = w;
    d->Height = h;
    return D3D_OK;
}

HRESULT Surface::LockRect(D3DLOCKED_RECT* r, CONST RECT* rect, DWORD flags)
{
    if (tex)
    {
        return tex->Lock(face, level, r, rect, flags);
    }

    if (!r || (!lockable && sid))
    {
        return D3DERR_INVALIDCALL;
    }

    if (!mem)
    {
        mem = (BYTE*)Alloc(pitch * rows);

        if (!mem)
        {
            return E_OUTOFMEMORY;
        }
    }

    if (sid && !(flags & D3DLOCK_DISCARD))
    {
        Gpu::Download(sid, 0, 0, mem, pitch, w, h, IsDxt(format));
    }

    ULONG x = rect ? (ULONG)rect->left : 0, y = rect ? (ULONG)rect->top : 0;

    r->pBits = mem + (IsDxt(format) ? (y / 4) * pitch + (x / 4) * (format == D3DFMT_DXT1 ? 8 : 16) : y * pitch + x * BytesPerPixel(format));
    r->Pitch = (INT)pitch;
    return D3D_OK;
}

HRESULT Surface::UnlockRect()
{
    if (tex)
    {
        return tex->Unlock(face, level);
    }

    if (sid && mem)
    {
        Gpu::UploadImage(sid, 0, 0, mem, pitch, w, h, IsDxt(format));
    }

    return D3D_OK;
}

// GetDC: DIB-копия (32 бит), при ReleaseDC — обратно в поверхность
HRESULT Surface::GetDC(HDC* out)
{
    D3DFORMAT f = Format();

    if (!out || (f != D3DFMT_X8R8G8B8 && f != D3DFMT_A8R8G8B8))
    {
        return D3DERR_INVALIDCALL;
    }

    ULONG sw = Width(), sh = Height();

    if (!gdc)
    {
        BITMAPINFO bi;
        memset(&bi, 0, sizeof(bi));
        bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bi.bmiHeader.biWidth = (LONG)sw;
        bi.bmiHeader.biHeight = -(LONG)sh;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        gdc = CreateCompatibleDC(NULL);
        gbmp = CreateDIBSection(gdc, &bi, DIB_RGB_COLORS, &gbits, NULL, 0);
        SelectObject(gdc, gbmp);
    }

    D3DLOCKED_RECT r;

    if (SUCCEEDED(LockRect(&r, NULL, D3DLOCK_READONLY)))
    {
        for (ULONG y = 0; y < sh; y++)
        {
            memcpy((BYTE*)gbits + y * sw * 4, (BYTE*)r.pBits + y * r.Pitch, sw * 4);
        }

        UnlockRect();
    }

    *out = gdc;
    return D3D_OK;
}

HRESULT Surface::ReleaseDC(HDC hdc)
{
    if (hdc != gdc || !gdc)
    {
        return D3DERR_INVALIDCALL;
    }

    GdiFlush();

    D3DLOCKED_RECT r;
    ULONG sw = Width(), sh = Height();

    if (SUCCEEDED(LockRect(&r, NULL, D3DLOCK_DISCARD)))
    {
        for (ULONG y = 0; y < sh; y++)
        {
            memcpy((BYTE*)r.pBits + y * r.Pitch, (BYTE*)gbits + y * sw * 4, sw * 4);
        }

        if (tex)
        {
            tex->L(face, level)->dirty = true;
        }

        UnlockRect();
    }

    return D3D_OK;
}

// ============================================================
// шейдеры и описания
// ============================================================

void Shader::Destroy()
{
    if (dev && Gpu::ready)
    {
        ULONG b[3] = { dev->cid, id, type };
        Gpu::Cmd3d(1060, b, 3);
    }

    Free(code);
}

HRESULT Device::NewShader(CONST DWORD* code, ULONG type, Shader** out)
{
    if (!code || !out)
    {
        return D3DERR_INVALIDCALL;
    }

    // длина: до маркера конца, комментарии пропускаются
    ULONG words = 1;

    while (words < 65536)
    {
        DWORD t = code[words];

        if (t == 0x0000FFFF)
        {
            words++;
            break;
        }

        if ((t & 0xFFFF) == 0xFFFE)
        {
            words += 1 + (t >> 16);
            continue;
        }

        words++;
    }

    Shader* s = new Shader();
    s->refs = 1;
    s->dev = this;
    s->type = type;
    s->id = Gpu::NewShader();
    s->words = words;
    s->code = (DWORD*)Alloc(words * 4);
    memcpy(s->code, code, words * 4);

    ULONG* b = Gpu::Begin3d(1059, 3 + words);
    b[0] = cid;
    b[1] = s->id;
    b[2] = type;
    memcpy(b + 3, code, words * 4);

    *out = s;
    return D3D_OK;
}

HRESULT Device::CreateVertexDeclaration(CONST D3DVERTEXELEMENT9* e, IDirect3DVertexDeclaration9** out)
{
    if (!e || !out)
    {
        return D3DERR_INVALIDCALL;
    }

    VertexDecl* d = new VertexDecl();
    d->refs = 1;
    d->dev = this;

    ULONG n = 0;

    while (n < 64 && e[n].Stream != 0xFF)
    {
        d->e[n] = e[n];
        n++;
    }

    D3DVERTEXELEMENT9 end = D3DDECL_END();
    d->e[n] = end;
    d->count = n;
    *out = d;
    return D3D_OK;
}

// FVF -> описание вершины (кэш на устройстве)
VertexDecl* Device::DeclFor(DWORD fvf)
{
    for (ULONG i = 0; i < fvfCount; i++)
    {
        if (fvfDecls[i]->fvf == fvf)
        {
            return fvfDecls[i];
        }
    }

    D3DVERTEXELEMENT9 e[20];
    ULONG n = 0;
    WORD off = 0;

    auto add = [&](BYTE type, BYTE usage, BYTE index, WORD size)
    {
        e[n].Stream = 0;
        e[n].Offset = off;
        e[n].Type = type;
        e[n].Method = D3DDECLMETHOD_DEFAULT;
        e[n].Usage = usage;
        e[n].UsageIndex = index;
        n++;
        off = (WORD)(off + size);
    };

    switch (fvf & D3DFVF_POSITION_MASK)
    {
    case D3DFVF_XYZ: add(D3DDECLTYPE_FLOAT3, D3DDECLUSAGE_POSITION, 0, 12); break;
    case D3DFVF_XYZRHW: add(D3DDECLTYPE_FLOAT4, D3DDECLUSAGE_POSITIONT, 0, 16); break;
    case D3DFVF_XYZW: add(D3DDECLTYPE_FLOAT4, D3DDECLUSAGE_POSITION, 0, 16); break;
    case D3DFVF_XYZB1: case D3DFVF_XYZB2: case D3DFVF_XYZB3: case D3DFVF_XYZB4: case D3DFVF_XYZB5:
    {
        ULONG weights = ((fvf & D3DFVF_POSITION_MASK) - D3DFVF_XYZB1) / 2 + 1;
        add(D3DDECLTYPE_FLOAT3, D3DDECLUSAGE_POSITION, 0, 12);

        if (fvf & D3DFVF_LASTBETA_UBYTE4 || fvf & D3DFVF_LASTBETA_D3DCOLOR)
        {
            weights--;
        }

        if (weights)
        {
            add((BYTE)(D3DDECLTYPE_FLOAT1 + weights - 1), D3DDECLUSAGE_BLENDWEIGHT, 0, (WORD)(weights * 4));
        }

        if (fvf & (D3DFVF_LASTBETA_UBYTE4 | D3DFVF_LASTBETA_D3DCOLOR))
        {
            add((fvf & D3DFVF_LASTBETA_UBYTE4) ? D3DDECLTYPE_UBYTE4 : D3DDECLTYPE_D3DCOLOR, D3DDECLUSAGE_BLENDINDICES, 0, 4);
        }
        break;
    }
    default: break;
    }

    if (fvf & D3DFVF_NORMAL) add(D3DDECLTYPE_FLOAT3, D3DDECLUSAGE_NORMAL, 0, 12);
    if (fvf & D3DFVF_PSIZE) add(D3DDECLTYPE_FLOAT1, D3DDECLUSAGE_PSIZE, 0, 4);
    if (fvf & D3DFVF_DIFFUSE) add(D3DDECLTYPE_D3DCOLOR, D3DDECLUSAGE_COLOR, 0, 4);
    if (fvf & D3DFVF_SPECULAR) add(D3DDECLTYPE_D3DCOLOR, D3DDECLUSAGE_COLOR, 1, 4);

    ULONG texCount = (fvf & D3DFVF_TEXCOUNT_MASK) >> D3DFVF_TEXCOUNT_SHIFT;

    for (ULONG t = 0; t < texCount && t < 8; t++)
    {
        ULONG fmt = (fvf >> (16 + t * 2)) & 3;     // 0 — 2 числа, 1 — 3, 2 — 4, 3 — 1
        static const BYTE types[4] = { D3DDECLTYPE_FLOAT2, D3DDECLTYPE_FLOAT3, D3DDECLTYPE_FLOAT4, D3DDECLTYPE_FLOAT1 };
        static const BYTE sizes[4] = { 8, 12, 16, 4 };
        add(types[fmt], D3DDECLUSAGE_TEXCOORD, (BYTE)t, sizes[fmt]);
    }

    D3DVERTEXELEMENT9 end = D3DDECL_END();
    e[n] = end;

    IDirect3DVertexDeclaration9* d = NULL;

    if (FAILED(CreateVertexDeclaration(e, &d)))
    {
        return NULL;
    }

    VertexDecl* vd = (VertexDecl*)d;
    vd->fvf = fvf;

    if (fvfCount < 32)
    {
        fvfDecls[fvfCount++] = vd;     // ссылка остаётся в кэше
    }

    return vd;
}

// ============================================================
// устройство: создание, буферы кадра
// ============================================================

HRESULT Direct3D::CreateDevice(UINT adapter, D3DDEVTYPE type, HWND focus, DWORD flags, D3DPRESENT_PARAMETERS* pp, IDirect3DDevice9** out)
{
    if (adapter || type != D3DDEVTYPE_HAL || !pp || !out)
    {
        return D3DERR_INVALIDCALL;
    }

    Device* d = new Device();
    d->refs = 1;

    HRESULT hr = d->Init(this, focus, flags, pp);

    if (FAILED(hr))
    {
        d->Destroy();
        delete d;
        *out = NULL;
        return hr;
    }

    AddRef();
    *out = d;
    return D3D_OK;
}

Surface* Device::NewSurface(ULONG w, ULONG h, D3DFORMAT f, DWORD usage, D3DPOOL pool, bool onCard, bool lockable)
{
    Surface* s = new Surface();

    s->refs = 1;
    s->dev = this;
    s->w = w ? w : 1;
    s->h = h ? h : 1;
    s->format = f;
    s->usage = usage;
    s->pool = pool;
    s->lockable = lockable;
    Layout(f, s->w, s->h, &s->pitch, &s->rows);

    if (onCard)
    {
        ULONG flags = 0;

        if (usage & D3DUSAGE_RENDERTARGET) flags |= 1u << 6;
        if (usage & D3DUSAGE_DEPTHSTENCIL) flags |= 1u << 7;

        s->sid = Gpu::NewSid();
        Gpu::Define(s->sid, flags, SvgaFormat(f), 1, 1, s->w, s->h);
    }

    return s;
}

HRESULT Device::MakeBuffers()
{
    HWND wnd = pp.hDeviceWindow ? pp.hDeviceWindow : focus;

    if (!pp.Windowed)
    {
        // полный экран: режим экрана под задний буфер
        DEVMODEA dm;
        memset(&dm, 0, sizeof(dm));
        dm.dmSize = sizeof(dm);
        EnumDisplaySettingsA(NULL, ENUM_CURRENT_SETTINGS, &dm);

        if (dm.dmPelsWidth != pp.BackBufferWidth || dm.dmPelsHeight != pp.BackBufferHeight || dm.dmBitsPerPel != 32)
        {
            dm.dmPelsWidth = pp.BackBufferWidth;
            dm.dmPelsHeight = pp.BackBufferHeight;
            dm.dmBitsPerPel = 32;
            dm.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_BITSPERPEL;

            if (ChangeDisplaySettingsA(&dm, CDS_FULLSCREEN) == DISP_CHANGE_SUCCESSFUL)
            {
                changedMode = true;
            }
            else
            {
                Log("device: mode %lux%lu failed", pp.BackBufferWidth, pp.BackBufferHeight);
            }
        }

        if (wnd)
        {
            SetWindowPos(wnd, HWND_TOPMOST, 0, 0, (int)pp.BackBufferWidth, (int)pp.BackBufferHeight, SWP_SHOWWINDOW);
        }

        // экран сменился: рабочая область драйвера тоже
        Gpu::Flush();
        ExtEscape(Gpu::dc, DGPU_ESC_QUERY, 0, NULL, sizeof(Gpu::info), (LPSTR)&Gpu::info);
    }
    else if (wnd && (pp.BackBufferWidth == 0 || pp.BackBufferHeight == 0))
    {
        RECT r;
        GetClientRect(wnd, &r);
        pp.BackBufferWidth = r.right > 0 ? (UINT)r.right : 1;
        pp.BackBufferHeight = r.bottom > 0 ? (UINT)r.bottom : 1;
    }

    if (pp.BackBufferWidth == 0) pp.BackBufferWidth = 640;
    if (pp.BackBufferHeight == 0) pp.BackBufferHeight = 480;
    if (pp.BackBufferFormat == D3DFMT_UNKNOWN) pp.BackBufferFormat = D3DFMT_X8R8G8B8;
    if (pp.BackBufferCount == 0) pp.BackBufferCount = 1;

    back = NewSurface(pp.BackBufferWidth, pp.BackBufferHeight, pp.BackBufferFormat, D3DUSAGE_RENDERTARGET, D3DPOOL_DEFAULT, true,
        (pp.Flags & D3DPRESENTFLAG_LOCKABLE_BACKBUFFER) != 0);
    target = back;
    target->AddRef();

    if (pp.EnableAutoDepthStencil)
    {
        depth = NewSurface(pp.BackBufferWidth, pp.BackBufferHeight, pp.AutoDepthStencilFormat, D3DUSAGE_DEPTHSTENCIL, D3DPOOL_DEFAULT,
            true, false);
        zs = depth;
        zs->AddRef();
    }

    SendTargets();

    st.vp.X = 0;
    st.vp.Y = 0;
    st.vp.Width = pp.BackBufferWidth;
    st.vp.Height = pp.BackBufferHeight;
    st.vp.MinZ = 0.0f;
    st.vp.MaxZ = 1.0f;
    SendViewport();

    // экран и глубина чистые (у карты новая глубина не определена — игры, не чистящие Z, иначе ничего не видят)
    ULONG clr[5] = { cid, depth ? 7u : 1u, 0xFF000000, F2U(1.0f), 0 };
    Gpu::Cmd3d(1057, clr, 5);
    Gpu::Flush();

    SpewInstall();
    Log("device: %lux%lu fmt %lu depth %lu windowed %lu wnd %lX", pp.BackBufferWidth, pp.BackBufferHeight, (ULONG)pp.BackBufferFormat,
        pp.EnableAutoDepthStencil ? (ULONG)pp.AutoDepthStencilFormat : 0, (ULONG)pp.Windowed, (ULONG)(ULONG_PTR)wnd);
    return D3D_OK;
}

void Device::FreeBuffers()
{
    if (target) { target->Release(); target = NULL; }
    if (zs) { zs->Release(); zs = NULL; }
    if (back) { back->Release(); back = NULL; }
    if (depth) { depth->Release(); depth = NULL; }
    if (scaled) { scaled->Release(); scaled = NULL; }
}

HRESULT Device::Init(Direct3D* parent, HWND focusWindow, DWORD flags, D3DPRESENT_PARAMETERS* params)
{
    InitMaps();

    d3d = parent;
    focus = focusWindow;
    behavior = flags;
    pp = *params;
    cid = Gpu::NewCid();

    chain = new SwapChain();
    chain->refs = 1;
    chain->dev = this;

    ULONG b[1] = { cid };
    Gpu::Cmd3d(1045, b, 1);     // CONTEXT_DEFINE

    upVb = new VertexBuffer(this, 1u << 20, D3DUSAGE_DYNAMIC, 0, D3DPOOL_DEFAULT);
    upIb = new IndexBuffer(this, 1u << 18, D3DUSAGE_DYNAMIC, D3DFMT_INDEX16, D3DPOOL_DEFAULT);

    SendDefaults();

    HRESULT hr = MakeBuffers();

    *params = pp;
    return hr;
}

void Device::Destroy()
{
    Gpu::Flush();

    for (ULONG i = 0; i < MaxSamplers; i++) SetRef((IUnknown**)&st.tex[i], NULL);
    for (ULONG i = 0; i < NumStreams; i++) SetRef((IUnknown**)&st.stream[i].vb, NULL);
    SetRef((IUnknown**)&st.ib, NULL);
    SetRef((IUnknown**)&st.decl, NULL);
    SetRef((IUnknown**)&st.vs, NULL);
    SetRef((IUnknown**)&st.ps, NULL);

    for (ULONG i = 0; i < fvfCount; i++)
    {
        fvfDecls[i]->Release();
    }

    fvfCount = 0;

    FreeBuffers();

    if (upVb) { upVb->Release(); upVb = NULL; }
    if (upIb) { upIb->Release(); upIb = NULL; }
    if (chain) { chain->Release(); chain = NULL; }

    if (cid)
    {
        ULONG b[1] = { cid };
        Gpu::Cmd3d(1046, b, 1);     // CONTEXT_DESTROY
        Gpu::Flush();
    }

    if (changedMode)
    {
        ChangeDisplaySettingsA(NULL, 0);
        changedMode = false;
    }

    if (d3d)
    {
        Log("device: released after %lu frames, %lu draws, %lu submits, %lu rejected", frames, draws, Gpu::submits, Gpu::rejects);
        d3d->Release();
        d3d = NULL;
    }
}

HRESULT Device::Reset(D3DPRESENT_PARAMETERS* params)
{
    if (!params)
    {
        return D3DERR_INVALIDCALL;
    }

    Gpu::Flush();
    FreeBuffers();

    if (changedMode && params->Windowed)
    {
        ChangeDisplaySettingsA(NULL, 0);
        changedMode = false;
        ExtEscape(Gpu::dc, DGPU_ESC_QUERY, 0, NULL, sizeof(Gpu::info), (LPSTR)&Gpu::info);
    }

    pp = *params;

    // Reset возвращает состояния к значениям по умолчанию
    for (ULONG i = 0; i < MaxSamplers; i++) SetRef((IUnknown**)&st.tex[i], NULL);
    for (ULONG i = 0; i < NumStreams; i++) SetRef((IUnknown**)&st.stream[i].vb, NULL);
    SetRef((IUnknown**)&st.ib, NULL);
    SetRef((IUnknown**)&st.decl, NULL);
    SetRef((IUnknown**)&st.vs, NULL);
    SetRef((IUnknown**)&st.ps, NULL);
    SendDefaults();

    HRESULT hr = MakeBuffers();
    *params = pp;
    return hr;
}

void Device::SetRef(IUnknown** slot, IUnknown* p)
{
    if (*slot == p)
    {
        return;
    }

    if (p) p->AddRef();
    if (*slot) (*slot)->Release();
    *slot = p;
}

ULONG Device::TransformIndex(D3DTRANSFORMSTATETYPE t)
{
    if (t == D3DTS_WORLD) return 0;
    if (t == D3DTS_VIEW) return 1;
    if (t == D3DTS_PROJECTION) return 2;
    if (t >= D3DTS_TEXTURE0 && t <= D3DTS_TEXTURE7) return 3 + (t - D3DTS_TEXTURE0);
    if ((ULONG)t >= 257 && (ULONG)t <= 259) return 11 + ((ULONG)t - 257);
    return NumTransforms;
}

// ============================================================
// передача состояний карте
// ============================================================

void Device::SendRs(DWORD s, DWORD v)
{
    if (s >= 256 || !rsMap[s])
    {
        return;
    }

    ULONG name = rsMap[s];
    ULONG value = v;

    switch (s)
    {
    case D3DRS_ZENABLE: value = v ? 1 : 0; break;
    case D3DRS_SRCBLEND: case D3DRS_SRCBLENDALPHA:
        value = v == D3DBLEND_BOTHSRCALPHA ? 5 : v == D3DBLEND_BOTHINVSRCALPHA ? 6 : BlendValue(v);
        break;
    case D3DRS_DESTBLEND: case D3DRS_DESTBLENDALPHA:
        value = BlendValue(v);
        break;
    case D3DRS_ALPHAREF: value = F2U((float)(int)(v & 255) / 255.0f); break;
    case D3DRS_CULLMODE: value = v == D3DCULL_CW ? 2 : v == D3DCULL_CCW ? 3 : 1; break;
    default: break;
    }

    ULONG b[3] = { cid, name, value };
    Gpu::Cmd3d(1049, b, 3);

    // BOTHSRCALPHA задаёт сразу и приёмник
    if (s == D3DRS_SRCBLEND && (v == D3DBLEND_BOTHSRCALPHA || v == D3DBLEND_BOTHINVSRCALPHA))
    {
        ULONG d[3] = { cid, 33, v == D3DBLEND_BOTHSRCALPHA ? 6u : 5u };
        Gpu::Cmd3d(1049, d, 3);
    }
}

void Device::SendTss(DWORD stage, DWORD type, DWORD v)
{
    ULONG name = 0, value = v;

    switch (type)
    {
    case D3DTSS_COLOROP: name = 2; value = TopValue(v); break;
    case D3DTSS_COLORARG1: name = 3; value = ArgValue(v); break;
    case D3DTSS_COLORARG2: name = 4; value = ArgValue(v); break;
    case D3DTSS_ALPHAOP: name = 5; value = TopValue(v); break;
    case D3DTSS_ALPHAARG1: name = 6; value = ArgValue(v); break;
    case D3DTSS_ALPHAARG2: name = 7; value = ArgValue(v); break;
    case D3DTSS_TEXCOORDINDEX: name = 14; break;
    case D3DTSS_TEXTURETRANSFORMFLAGS: name = 15; break;
    default: return;
    }

    ULONG b[4] = { cid, stage, name, value };
    Gpu::Cmd3d(1051, b, 4);
}

void Device::SendSs(DWORD sampler, DWORD type, DWORD v)
{
    ULONG name = 0;

    switch (type)
    {
    case D3DSAMP_ADDRESSU: name = 8; break;
    case D3DSAMP_ADDRESSV: name = 9; break;
    case D3DSAMP_ADDRESSW: name = 23; break;     // как в рендере карты (TsAddrW)
    case D3DSAMP_BORDERCOLOR: name = 13; break;
    case D3DSAMP_MAGFILTER: name = 11; break;
    case D3DSAMP_MINFILTER: name = 12; break;
    case D3DSAMP_MIPFILTER: name = 10; break;
    default: return;
    }

    ULONG b[4] = { cid, sampler, name, v };
    Gpu::Cmd3d(1051, b, 4);
}

void Device::SendTexture(DWORD sampler)
{
    ULONG sid = 0xFFFFFFFF;
    IDirect3DBaseTexture9* t = st.tex[sampler];

    if (t)
    {
        D3DRESOURCETYPE type = t->GetType();

        if (type == D3DRTYPE_TEXTURE) sid = ((Texture*)t)->t.sid;
        else if (type == D3DRTYPE_CUBETEXTURE) sid = ((CubeTexture*)t)->t.sid;

        if (!sid) sid = 0xFFFFFFFF;
    }

    ULONG b[4] = { cid, sampler, 1, sid };
    Gpu::Cmd3d(1051, b, 4);
}

void Device::SendTransform(ULONG i)
{
    static const BYTE types[NumTransforms] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14 };
    ULONG* b = Gpu::Begin3d(1047, 18);

    b[0] = cid;
    b[1] = types[i];
    memcpy(b + 2, &st.tr[i], 64);
}

void Device::SendViewport()
{
    ULONG b[5] = { cid, st.vp.X, st.vp.Y, st.vp.Width, st.vp.Height };
    Gpu::Cmd3d(1055, b, 5);

    ULONG z[3] = { cid, F2U(st.vp.MinZ), F2U(st.vp.MaxZ) };
    Gpu::Cmd3d(1048, z, 3);
}

void Device::SendTargets()
{
    ULONG c[5] = { cid, 2, target ? target->Sid() : 0xFFFFFFFF, target ? target->Face() : 0, target ? target->Mip() : 0 };
    Gpu::Cmd3d(1050, c, 5);

    for (ULONG type = 0; type < 2; type++)
    {
        ULONG d[5] = { cid, type, zs ? zs->Sid() : 0xFFFFFFFF, zs ? zs->Face() : 0, zs ? zs->Mip() : 0 };
        Gpu::Cmd3d(1050, d, 5);
    }
}

void Device::SendShader(ULONG type)
{
    Shader* s = type == 1 ? st.vs : st.ps;
    ULONG b[3] = { cid, type, s ? s->id : 0xFFFFFFFF };
    Gpu::Cmd3d(1061, b, 3);
}

void Device::SendConstF(ULONG type, ULONG reg, ULONG count)
{
    while (count)
    {
        ULONG part = count > 64 ? 64 : count;
        ULONG* b = Gpu::Begin3d(1062, 4 + part * 4);

        b[0] = cid;
        b[1] = reg;
        b[2] = type;
        b[3] = 0;
        memcpy(b + 4, type == 1 ? st.vsF[reg] : st.psF[reg], part * 16);
        reg += part;
        count -= part;
    }
}

void Device::SendConstI(ULONG type, ULONG reg, ULONG count)
{
    ULONG* b = Gpu::Begin3d(1062, 4 + count * 4);

    b[0] = cid;
    b[1] = reg;
    b[2] = type;
    b[3] = 1;
    memcpy(b + 4, type == 1 ? st.vsI[reg] : st.psI[reg], count * 16);
}

void Device::SendConstB(ULONG type, ULONG reg, ULONG count)
{
    ULONG* b = Gpu::Begin3d(1062, 4 + count * 4);

    b[0] = cid;
    b[1] = reg;
    b[2] = type;
    b[3] = 2;

    for (ULONG i = 0; i < count; i++)
    {
        b[4 + i * 4] = (type == 1 ? st.vsB : st.psB)[reg + i] ? 1 : 0;
        b[5 + i * 4] = b[6 + i * 4] = b[7 + i * 4] = 0;
    }
}

// значения по умолчанию Direct3D 9
void Device::SendDefaults()
{
    DWORD* rs = st.rs;

    memset(rs, 0, sizeof(st.rs));
    rs[D3DRS_ZENABLE] = pp.EnableAutoDepthStencil ? D3DZB_TRUE : D3DZB_FALSE;
    rs[D3DRS_FILLMODE] = D3DFILL_SOLID;
    rs[D3DRS_SHADEMODE] = D3DSHADE_GOURAUD;
    rs[D3DRS_ZWRITEENABLE] = TRUE;
    rs[D3DRS_LASTPIXEL] = TRUE;
    rs[D3DRS_SRCBLEND] = D3DBLEND_ONE;
    rs[D3DRS_DESTBLEND] = D3DBLEND_ZERO;
    rs[D3DRS_CULLMODE] = D3DCULL_CCW;
    rs[D3DRS_ZFUNC] = D3DCMP_LESSEQUAL;
    rs[D3DRS_ALPHAFUNC] = D3DCMP_ALWAYS;
    rs[D3DRS_FOGEND] = F2U(1.0f);
    rs[D3DRS_FOGDENSITY] = F2U(1.0f);
    rs[D3DRS_STENCILFAIL] = D3DSTENCILOP_KEEP;
    rs[D3DRS_STENCILZFAIL] = D3DSTENCILOP_KEEP;
    rs[D3DRS_STENCILPASS] = D3DSTENCILOP_KEEP;
    rs[D3DRS_STENCILFUNC] = D3DCMP_ALWAYS;
    rs[D3DRS_STENCILMASK] = 0xFFFFFFFF;
    rs[D3DRS_STENCILWRITEMASK] = 0xFFFFFFFF;
    rs[D3DRS_TEXTUREFACTOR] = 0xFFFFFFFF;
    rs[D3DRS_CLIPPING] = TRUE;
    rs[D3DRS_LIGHTING] = TRUE;
    rs[D3DRS_COLORVERTEX] = TRUE;
    rs[D3DRS_LOCALVIEWER] = TRUE;
    rs[D3DRS_DIFFUSEMATERIALSOURCE] = D3DMCS_COLOR1;
    rs[D3DRS_SPECULARMATERIALSOURCE] = D3DMCS_COLOR2;
    rs[D3DRS_POINTSIZE] = F2U(1.0f);
    rs[D3DRS_POINTSIZE_MIN] = F2U(1.0f);
    rs[D3DRS_POINTSCALE_A] = F2U(1.0f);
    rs[D3DRS_POINTSIZE_MAX] = F2U(64.0f);
    rs[D3DRS_MULTISAMPLEANTIALIAS] = TRUE;
    rs[D3DRS_MULTISAMPLEMASK] = 0xFFFFFFFF;
    rs[D3DRS_COLORWRITEENABLE] = 0xF;
    rs[D3DRS_BLENDOP] = D3DBLENDOP_ADD;
    rs[D3DRS_CCW_STENCILFAIL] = D3DSTENCILOP_KEEP;
    rs[D3DRS_CCW_STENCILZFAIL] = D3DSTENCILOP_KEEP;
    rs[D3DRS_CCW_STENCILPASS] = D3DSTENCILOP_KEEP;
    rs[D3DRS_CCW_STENCILFUNC] = D3DCMP_ALWAYS;
    rs[D3DRS_COLORWRITEENABLE1] = 0xF;
    rs[D3DRS_COLORWRITEENABLE2] = 0xF;
    rs[D3DRS_COLORWRITEENABLE3] = 0xF;
    rs[D3DRS_BLENDFACTOR] = 0xFFFFFFFF;
    rs[D3DRS_SRCBLENDALPHA] = D3DBLEND_ONE;
    rs[D3DRS_DESTBLENDALPHA] = D3DBLEND_ZERO;
    rs[D3DRS_BLENDOPALPHA] = D3DBLENDOP_ADD;

    for (ULONG s = 0; s < MaxStages; s++)
    {
        DWORD* t = st.tss[s];

        memset(t, 0, 33 * 4);
        t[D3DTSS_COLOROP] = s == 0 ? D3DTOP_MODULATE : D3DTOP_DISABLE;
        t[D3DTSS_COLORARG1] = D3DTA_TEXTURE;
        t[D3DTSS_COLORARG2] = D3DTA_CURRENT;
        t[D3DTSS_ALPHAOP] = s == 0 ? D3DTOP_SELECTARG1 : D3DTOP_DISABLE;
        t[D3DTSS_ALPHAARG1] = D3DTA_TEXTURE;
        t[D3DTSS_ALPHAARG2] = D3DTA_CURRENT;
        t[D3DTSS_TEXCOORDINDEX] = s;
        t[D3DTSS_COLORARG0] = D3DTA_CURRENT;
        t[D3DTSS_ALPHAARG0] = D3DTA_CURRENT;
        t[D3DTSS_RESULTARG] = D3DTA_CURRENT;
    }

    for (ULONG s = 0; s < MaxSamplers; s++)
    {
        DWORD* t = st.ss[s];

        memset(t, 0, 14 * 4);
        t[D3DSAMP_ADDRESSU] = D3DTADDRESS_WRAP;
        t[D3DSAMP_ADDRESSV] = D3DTADDRESS_WRAP;
        t[D3DSAMP_ADDRESSW] = D3DTADDRESS_WRAP;
        t[D3DSAMP_MAGFILTER] = D3DTEXF_POINT;
        t[D3DSAMP_MINFILTER] = D3DTEXF_POINT;
        t[D3DSAMP_MIPFILTER] = D3DTEXF_NONE;
        t[D3DSAMP_MAXANISOTROPY] = 1;
    }

    for (ULONG i = 0; i < NumTransforms; i++)
    {
        memset(&st.tr[i], 0, sizeof(D3DMATRIX));
        st.tr[i]._11 = st.tr[i]._22 = st.tr[i]._33 = st.tr[i]._44 = 1.0f;
    }

    st.fvf = 0;
    memset(st.vsF, 0, sizeof(st.vsF));
    memset(st.psF, 0, sizeof(st.psF));
    memset(st.vsI, 0, sizeof(st.vsI));
    memset(st.psI, 0, sizeof(st.psI));
    memset(st.vsB, 0, sizeof(st.vsB));
    memset(st.psB, 0, sizeof(st.psB));
    memset(&st.material, 0, sizeof(st.material));
    st.scissor.left = st.scissor.top = 0;
    st.scissor.right = (LONG)pp.BackBufferWidth;
    st.scissor.bottom = (LONG)pp.BackBufferHeight;

    // сторона «лицом» — по часовой (как в D3D): отсечение CW/CCW = передняя/задняя
    ULONG fw[3] = { cid, 43, 1 };     // SVGA3D_FRONTWINDING_CW = 1 (2 = CCW)
    Gpu::Cmd3d(1049, fw, 3);

    SendAll();
}

// всё текущее состояние — карте (после Apply блока состояний и при создании)
void Device::SendAll()
{
    for (ULONG s = 0; s < 256; s++)
    {
        if (rsMap[s])
        {
            SendRs(s, st.rs[s]);
        }
    }

    for (ULONG s = 0; s < MaxStages; s++)
    {
        for (ULONG t = 1; t < 33; t++)
        {
            SendTss(s, t, st.tss[s][t]);
        }
    }

    for (ULONG s = 0; s < MaxSamplers; s++)
    {
        for (ULONG t = 1; t < 14; t++)
        {
            SendSs(s, t, st.ss[s][t]);
        }

        SendTexture(s);
    }

    for (ULONG i = 0; i < NumTransforms; i++)
    {
        SendTransform(i);
    }

    SendShader(1);
    SendShader(2);
    SendConstF(1, 0, VsConsts);
    SendConstF(2, 0, PsConsts);
    SendConstI(1, 0, 16);
    SendConstI(2, 0, 16);
    SendConstB(1, 0, 16);
    SendConstB(2, 0, 16);

    if (back)
    {
        SendViewport();
        RECT& r = st.scissor;
        ULONG b[5] = { cid, (ULONG)r.left, (ULONG)r.top, (ULONG)(r.right - r.left), (ULONG)(r.bottom - r.top) };
        Gpu::Cmd3d(1064, b, 5);
    }
}

// ============================================================
// рисование
// ============================================================

static ULONG PrimType(D3DPRIMITIVETYPE p)
{
    switch (p)
    {
    case D3DPT_POINTLIST: return 2;
    case D3DPT_LINELIST: return 3;
    case D3DPT_LINESTRIP: return 4;
    case D3DPT_TRIANGLELIST: return 1;
    case D3DPT_TRIANGLESTRIP: return 5;
    case D3DPT_TRIANGLEFAN: return 6;
    default: return 0;
    }
}

HRESULT Device::Draw(D3DPRIMITIVETYPE prim, UINT count, bool indexed, ULONG isid, ULONG ioffset, ULONG iwidth, INT bias)
{
    VertexDecl* d = st.decl;
    ULONG type = PrimType(prim);

    if (!d || !type)
    {
        stats[StDrawNoDecl]++;
        return D3DERR_INVALIDCALL;
    }

    if (count == 0)
    {
        return D3D_OK;
    }

    // элементы с привязанным потоком
    ULONG n = 0;

    for (ULONG i = 0; i < d->count; i++)
    {
        const D3DVERTEXELEMENT9& e = d->e[i];

        if (e.Stream < NumStreams && st.stream[e.Stream].vb && e.Type <= D3DDECLTYPE_FLOAT16_4)
        {
            n++;
        }
    }

    if (n == 0)
    {
        stats[StDrawNoStream]++;
        return D3D_OK;
    }

    ULONG* b = Gpu::Begin3d(1063, 3 + n * 9 + 7);

    b[0] = cid;
    b[1] = n;
    b[2] = 1;

    ULONG k = 3;

    for (ULONG i = 0; i < d->count; i++)
    {
        const D3DVERTEXELEMENT9& e = d->e[i];

        if (!(e.Stream < NumStreams && st.stream[e.Stream].vb && e.Type <= D3DDECLTYPE_FLOAT16_4))
        {
            continue;
        }

        const Stream& s = st.stream[e.Stream];

        b[k++] = e.Type;
        b[k++] = e.Method;
        b[k++] = e.Usage;
        b[k++] = e.UsageIndex;
        b[k++] = s.vb->sid;
        b[k++] = s.offset + e.Offset;
        b[k++] = s.stride;
        b[k++] = 0;
        b[k++] = 0;
    }

    b[k++] = type;
    b[k++] = count;
    b[k++] = indexed ? isid : 0xFFFFFFFF;
    b[k++] = indexed ? ioffset : 0;
    b[k++] = indexed ? iwidth : 0;
    b[k++] = indexed ? iwidth : 0;
    b[k++] = (ULONG)bias;

    draws++;

    // разбор одного кадра (3000-й — уже после загрузки): каждая отрисовка в журнал
    if (frames == 3000)
    {
        DumpDraw(prim, count, indexed);
    }

    return D3D_OK;
}

// одна строка на отрисовку: шейдеры (версия, id), цель, текстуры, главные состояния
void Device::DumpDraw(D3DPRIMITIVETYPE prim, UINT count, bool indexed)
{
    char text[900];
    const DWORD* rs = st.rs;
    int at = wsprintfA(text, "draw %lu: prim %lu x%u%s vs %lu/%lX ps %lu/%lX rt %lu z %lu", draws, (ULONG)prim, count, indexed ? " idx" : "",
        st.vs ? st.vs->id : 0, st.vs && st.vs->code ? st.vs->code[0] : 0, st.ps ? st.ps->id : 0, st.ps && st.ps->code ? st.ps->code[0] : 0,
        target ? target->Sid() : 0, zs ? zs->Sid() : 0);

    at += wsprintfA(text + at, " | zen %lu zw %lu zf %lu cull %lu ab %lu %lu/%lu at %lu ref %lu cw %lX fog %lu light %lu",
        rs[D3DRS_ZENABLE], rs[D3DRS_ZWRITEENABLE], rs[D3DRS_ZFUNC], rs[D3DRS_CULLMODE], rs[D3DRS_ALPHABLENDENABLE], rs[D3DRS_SRCBLEND],
        rs[D3DRS_DESTBLEND], rs[D3DRS_ALPHATESTENABLE], rs[D3DRS_ALPHAREF], rs[D3DRS_COLORWRITEENABLE], rs[D3DRS_FOGENABLE], rs[D3DRS_LIGHTING]);

    for (ULONG i = 0; i < 8 && at < 820; i++)
    {
        IDirect3DBaseTexture9* bt = st.tex[i];

        if (!bt)
        {
            continue;
        }

        D3DRESOURCETYPE type = bt->GetType();
        TexCore* c = type == D3DRTYPE_TEXTURE ? &((Texture*)bt)->t : type == D3DRTYPE_CUBETEXTURE ? &((CubeTexture*)bt)->t : NULL;

        if (c)
        {
            at += wsprintfA(text + at, " | t%lu sid %lu %lux%lu f%lu p%lu", i, c->sid, c->w, c->h, (ULONG)c->format, (ULONG)c->pool);
        }
    }

    if (st.decl && at < 820)
    {
        at += wsprintfA(text + at, " | decl");

        for (ULONG i = 0; i < st.decl->count && at < 860; i++)
        {
            at += wsprintfA(text + at, " %lu.%lu:%lu@%lu", (ULONG)st.decl->e[i].Usage, (ULONG)st.decl->e[i].UsageIndex,
                (ULONG)st.decl->e[i].Type, (ULONG)st.decl->e[i].Stream);
        }
    }

    Log("%s", text);
}

static ULONG VertexCount(D3DPRIMITIVETYPE p, UINT count)
{
    switch (p)
    {
    case D3DPT_POINTLIST: return count;
    case D3DPT_LINELIST: return count * 2;
    case D3DPT_LINESTRIP: return count + 1;
    case D3DPT_TRIANGLELIST: return count * 3;
    case D3DPT_TRIANGLESTRIP: case D3DPT_TRIANGLEFAN: return count + 2;
    default: return 0;
    }
}

HRESULT Device::DrawPrimitiveUP(D3DPRIMITIVETYPE prim, UINT count, CONST void* data, UINT stride)
{
    stats[StDrawUp]++;
    ULONG bytes = VertexCount(prim, count) * stride;

    if (!data || !bytes)
    {
        return D3DERR_INVALIDCALL;
    }

    if (bytes > upVb->size)
    {
        return D3DERR_INVALIDCALL;
    }

    if (upVbPos + bytes > upVb->size)
    {
        upVbPos = 0;        // команды выполняются по порядку: старые рисования уже прочитали буфер
    }

    ULONG at = upVbPos;

    Gpu::UploadBuffer(upVb->sid, at, data, bytes);
    upVbPos = (upVbPos + bytes + 15) & ~15u;

    Stream saved = st.stream[0];
    st.stream[0].vb = upVb;
    st.stream[0].offset = at;
    st.stream[0].stride = stride;

    HRESULT hr = Draw(prim, count, false, 0, 0, 0, 0);

    st.stream[0] = saved;
    SetStreamSource(0, NULL, 0, 0);     // как в D3D: поток 0 сбрасывается
    return hr;
}

HRESULT Device::DrawIndexedPrimitiveUP(D3DPRIMITIVETYPE prim, UINT minIndex, UINT numVertices, UINT count, CONST void* indices,
    D3DFORMAT ifmt, CONST void* data, UINT stride)
{
    stats[StDrawUp]++;
    ULONG width = ifmt == D3DFMT_INDEX32 ? 4 : 2;
    ULONG ibytes = VertexCount(prim, count) * width;
    ULONG vbytes = (minIndex + numVertices) * stride;

    if (!indices || !data || !ibytes || !vbytes || vbytes > upVb->size || ibytes > upIb->size)
    {
        return D3DERR_INVALIDCALL;
    }

    if (upVbPos + vbytes > upVb->size) upVbPos = 0;
    if (upIbPos + ibytes > upIb->size) upIbPos = 0;

    ULONG vat = upVbPos, iat = upIbPos;

    Gpu::UploadBuffer(upVb->sid, vat, data, vbytes);
    Gpu::UploadBuffer(upIb->sid, iat, indices, ibytes);
    upVbPos = (upVbPos + vbytes + 15) & ~15u;
    upIbPos = (upIbPos + ibytes + 15) & ~15u;

    Stream saved = st.stream[0];
    st.stream[0].vb = upVb;
    st.stream[0].offset = vat;
    st.stream[0].stride = stride;

    HRESULT hr = Draw(prim, count, true, upIb->sid, iat, width, 0);

    st.stream[0] = saved;
    SetStreamSource(0, NULL, 0, 0);
    SetIndices(NULL);
    return hr;
}

HRESULT Device::Clear(DWORD count, CONST D3DRECT* rects, DWORD flags, D3DCOLOR color, float z, DWORD stencil)
{
    ULONG f = flags & 7;

    if (!zs)
    {
        f &= 1;
    }

    if (!f)
    {
        return D3D_OK;
    }

    if (!rects)
    {
        count = 0;
    }

    if (count > 256)
    {
        count = 256;
    }

    ULONG* b = Gpu::Begin3d(1057, 5 + count * 4);

    b[0] = cid;
    b[1] = f;
    b[2] = color;
    b[3] = F2U(z);
    b[4] = stencil;

    for (ULONG i = 0; i < count; i++)
    {
        b[5 + i * 4] = (ULONG)rects[i].x1;
        b[6 + i * 4] = (ULONG)rects[i].y1;
        b[7 + i * 4] = (ULONG)(rects[i].x2 - rects[i].x1);
        b[8 + i * 4] = (ULONG)(rects[i].y2 - rects[i].y1);
    }

    return D3D_OK;
}

HRESULT Device::SetRenderTarget(DWORD index, IDirect3DSurface9* s)
{
    stats[StSetTarget]++;

    if (index > 0)
    {
        return s ? D3DERR_INVALIDCALL : D3D_OK;
    }

    if (!s)
    {
        return D3DERR_INVALIDCALL;
    }

    SetRef((IUnknown**)&target, s);
    SendTargets();

    // D3D: смена цели 0 сбрасывает область вывода на всю цель
    st.vp.X = st.vp.Y = 0;
    st.vp.Width = target->Width();
    st.vp.Height = target->Height();
    st.vp.MinZ = 0.0f;
    st.vp.MaxZ = 1.0f;
    SendViewport();
    return D3D_OK;
}

HRESULT Device::SetDepthStencilSurface(IDirect3DSurface9* s)
{
    SetRef((IUnknown**)&zs, s);
    SendTargets();
    return D3D_OK;
}

static RECT FullRect(Surface* s)
{
    RECT r = { 0, 0, (LONG)s->Width(), (LONG)s->Height() };
    return r;
}

HRESULT Device::StretchRect(IDirect3DSurface9* src, CONST RECT* sr, IDirect3DSurface9* dst, CONST RECT* dr, D3DTEXTUREFILTERTYPE filter)
{
    stats[StStretchRect]++;
    Surface* s = (Surface*)src;
    Surface* d = (Surface*)dst;

    if (!s || !d || !s->Sid() || !d->Sid())
    {
        return D3DERR_INVALIDCALL;
    }

    RECT a = sr ? *sr : FullRect(s), c = dr ? *dr : FullRect(d);
    ULONG b[17] =
    {
        s->Sid(), s->Face(), s->Mip(), d->Sid(), d->Face(), d->Mip(),
        (ULONG)a.left, (ULONG)a.top, 0, (ULONG)(a.right - a.left), (ULONG)(a.bottom - a.top), 1,
        (ULONG)c.left, (ULONG)c.top, 0, (ULONG)(c.right - c.left), (ULONG)(c.bottom - c.top)
    };
    ULONG* p = Gpu::Begin3d(1043, 19);

    memcpy(p, b, sizeof(b));
    p[17] = 1;
    p[18] = filter == D3DTEXF_POINT ? 0 : 1;
    return D3D_OK;
}

HRESULT Device::ColorFill(IDirect3DSurface9* s, CONST RECT* r, D3DCOLOR color)
{
    stats[StColorFill]++;
    Surface* d = (Surface*)s;

    if (!d || !d->Sid())
    {
        return D3DERR_INVALIDCALL;
    }

    // очистка через временную смену цели
    Surface* old = target;
    old->AddRef();
    SetRef((IUnknown**)&target, d);
    SendTargets();

    RECT a = r ? *r : FullRect(d);
    ULONG b[9] = { cid, 1, color, F2U(1.0f), 0, (ULONG)a.left, (ULONG)a.top, (ULONG)(a.right - a.left), (ULONG)(a.bottom - a.top) };
    Gpu::Cmd3d(1057, b, 9);

    SetRef((IUnknown**)&target, old);
    old->Release();
    SendTargets();
    return D3D_OK;
}

HRESULT Device::UpdateSurface(IDirect3DSurface9* src, CONST RECT* srcRect, IDirect3DSurface9* dst, CONST POINT* dstPoint)
{
    if (stats[StUpdateSurface]++ < 8 && src && dst)
    {
        Log("UpdateSurface src %lux%lu fmt %lu rect %ld,%ld-%ld,%ld -> %lux%lu at %ld,%ld", ((Surface*)src)->Width(), ((Surface*)src)->Height(),
            (ULONG)((Surface*)src)->Format(), srcRect ? srcRect->left : -1, srcRect ? srcRect->top : -1, srcRect ? srcRect->right : -1,
            srcRect ? srcRect->bottom : -1, ((Surface*)dst)->Width(), ((Surface*)dst)->Height(), dstPoint ? dstPoint->x : -1, dstPoint ? dstPoint->y : -1);
    }

    Surface* s = (Surface*)src;
    Surface* d = (Surface*)dst;

    if (!s || !d)
    {
        return D3DERR_INVALIDCALL;
    }

    // часть источника (srcRect) -> в точку dstPoint: так Source грузит куски карт освещения в общие страницы
    RECT a = srcRect ? *srcRect : FullRect(s);
    LONG px = dstPoint ? dstPoint->x : 0, py = dstPoint ? dstPoint->y : 0;
    bool dxt = IsDxt(s->Format());

    if (a.left < 0 || a.top < 0 || a.right > (LONG)s->Width() || a.bottom > (LONG)s->Height() || a.right <= a.left ||
        a.bottom <= a.top || px < 0 || py < 0 || px + (a.right - a.left) > (LONG)d->Width() || py + (a.bottom - a.top) > (LONG)d->Height())
    {
        return D3DERR_INVALIDCALL;
    }

    D3DLOCKED_RECT lr;

    if (FAILED(s->LockRect(&lr, NULL, D3DLOCK_READONLY)))
    {
        return D3DERR_INVALIDCALL;
    }

    if (d->Sid())
    {
        const BYTE* at = (const BYTE*)lr.pBits + (dxt ? (a.top / 4) * lr.Pitch + (a.left / 4) * (s->Format() == D3DFMT_DXT1 ? 8 : 16) :
            a.top * lr.Pitch + a.left * BytesPerPixel(s->Format()));
        Gpu::UploadImage(d->Sid(), d->Face(), d->Mip(), at, (ULONG)lr.Pitch, (ULONG)(a.right - a.left), (ULONG)(a.bottom - a.top), dxt,
            (ULONG)px, (ULONG)py);
    }

    s->UnlockRect();
    return D3D_OK;
}

HRESULT Device::UpdateTexture(IDirect3DBaseTexture9* src, IDirect3DBaseTexture9* dst)
{
    stats[StUpdateTexture]++;
    if (!src || !dst || src->GetType() != dst->GetType())
    {
        return D3DERR_INVALIDCALL;
    }

    TexCore* s = src->GetType() == D3DRTYPE_TEXTURE ? &((Texture*)src)->t : &((CubeTexture*)src)->t;
    TexCore* d = dst->GetType() == D3DRTYPE_TEXTURE ? &((Texture*)dst)->t : &((CubeTexture*)dst)->t;

    if (!d->sid)
    {
        return D3DERR_INVALIDCALL;
    }

    // уровни сверху вниз: у источника может быть больше уровней
    ULONG skip = 0;

    while (skip < s->levels && s->L(0, skip)->w > d->w)
    {
        skip++;
    }

    for (ULONG f = 0; f < d->faces && f < s->faces; f++)
    {
        for (ULONG i = 0; i < d->levels && skip + i < s->levels; i++)
        {
            Level* l = s->L(f, skip + i);

            if (l->mem)
            {
                Gpu::UploadImage(d->sid, f, i, l->mem, l->pitch, l->w, l->h, IsDxt(s->format));
            }
        }
    }

    return D3D_OK;
}

HRESULT Device::GetRenderTargetData(IDirect3DSurface9* rt, IDirect3DSurface9* dst)
{
    stats[StGetRtData]++;
    Surface* s = (Surface*)rt;
    Surface* d = (Surface*)dst;

    if (!s || !d || !s->Sid() || s->Width() != d->Width() || s->Height() != d->Height())
    {
        return D3DERR_INVALIDCALL;
    }

    D3DLOCKED_RECT lr;

    if (d->tex)
    {
        return D3DERR_INVALIDCALL;
    }

    if (!d->mem)
    {
        d->mem = (BYTE*)Alloc(d->pitch * d->rows);
    }

    if (!d->mem)
    {
        return E_OUTOFMEMORY;
    }

    (void)lr;
    return Gpu::Download(s->Sid(), s->Face(), s->Mip(), d->mem, d->pitch, d->w, d->h, IsDxt(d->format)) ? D3D_OK : D3DERR_DRIVERINTERNALERROR;
}

// ============================================================
// Present: кадр на экран в клиентскую область окна
// ============================================================

HRESULT Device::DoPresent(CONST RECT* srcRect, CONST RECT* dstRect, HWND override)
{
    HWND wnd = override ? override : (pp.hDeviceWindow ? pp.hDeviceWindow : focus);
    RECT src = srcRect ? *srcRect : FullRect(back);
    RECT client = { 0, 0, (LONG)pp.BackBufferWidth, (LONG)pp.BackBufferHeight };
    POINT origin = { 0, 0 };

    if (wnd && pp.Windowed)
    {
        if (IsIconic(wnd))
        {
            Gpu::Flush();
            return D3D_OK;
        }

        GetClientRect(wnd, &client);
        ClientToScreen(wnd, &origin);
    }

    RECT dst = dstRect ? *dstRect : client;
    LONG sw = src.right - src.left, sh = src.bottom - src.top;
    LONG dw = dst.right - dst.left, dh = dst.bottom - dst.top;
    Surface* from = back;

    if (sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0)
    {
        Gpu::Flush();
        return D3D_OK;
    }

    // размеры разные: растянуть в промежуточную поверхность
    if (sw != dw || sh != dh)
    {
        if (!scaled || scaled->w != (ULONG)dw || scaled->h != (ULONG)dh)
        {
            if (scaled) scaled->Release();
            scaled = NewSurface((ULONG)dw, (ULONG)dh, D3DFMT_X8R8G8B8, D3DUSAGE_RENDERTARGET, D3DPOOL_DEFAULT, true, false);
        }

        RECT all = { 0, 0, dw, dh };
        StretchRect(back, &src, scaled, &all, D3DTEXF_LINEAR);
        from = scaled;
        src = all;
    }

    // на экран: обрезать по краям экрана
    LONG x = origin.x + dst.left, y = origin.y + dst.top, w = dw, h = dh, sx = src.left, sy = src.top;
    LONG screenW = (LONG)Gpu::info.width, screenH = (LONG)Gpu::info.height;

    if (x < 0) { sx -= x; w += x; x = 0; }
    if (y < 0) { sy -= y; h += y; y = 0; }
    if (x + w > screenW) w = screenW - x;
    if (y + h > screenH) h = screenH - y;

    if (w > 0 && h > 0)
    {
        ULONG b[7] = { from->Sid(), (ULONG)x, (ULONG)y, (ULONG)w, (ULONG)h, (ULONG)sx, (ULONG)sy };
        Gpu::Cmd3d(1058, b, 7);
    }

    if (frames == 0 || (frames & 63) == 0)
    {
        SpewInstall();
    }

    SpewPump();
    Gpu::Flush();
    frames++;

    if (frames == 1 || (frames & 1023) == 0)
    {
        Log("present: frame %lu, %lu draws, %lu submits, %lu rejected", frames, draws, Gpu::submits, Gpu::rejects);

        char text[512];
        int at = wsprintfA(text, "stats:");

        for (int i = 0; i < StCount; i++)
        {
            at += wsprintfA(text + at, " %s %lu", statNames[i], stats[i]);
        }

        Log("%s", text);
    }

    return D3D_OK;
}

HRESULT SwapChain::Present(CONST RECT* src, CONST RECT* dst, HWND wnd, CONST RGNDATA*, DWORD)
{
    return dev->DoPresent(src, dst, wnd);
}

HRESULT SwapChain::GetFrontBufferData(IDirect3DSurface9*)
{
    return D3DERR_NOTAVAILABLE;
}

HRESULT SwapChain::GetBackBuffer(UINT index, D3DBACKBUFFER_TYPE type, IDirect3DSurface9** out)
{
    return dev->GetBackBuffer(0, index, type, out);
}

HRESULT SwapChain::GetRasterStatus(D3DRASTER_STATUS* rs)
{
    return dev->GetRasterStatus(0, rs);
}

HRESULT SwapChain::GetDisplayMode(D3DDISPLAYMODE* mode)
{
    return dev->GetDisplayMode(0, mode);
}

HRESULT SwapChain::GetPresentParameters(D3DPRESENT_PARAMETERS* p)
{
    if (!p) return D3DERR_INVALIDCALL;
    *p = dev->pp;
    return D3D_OK;
}

// ============================================================
// текстуры: создание
// ============================================================

// кто вызвал: модуль+смещение для нескольких кадров стека (поиск циклов в игре)
// caller — адрес возврата из метода (_ReturnAddress): у кода игры часто нет указателей кадра, и
// RtlCaptureStackBackTrace дальше прокси не проходит; он идёт первым, затем то, что удалось собрать
static void LogCaller(const char* what, void* caller = NULL)
{
    void* frames[11] = {};
    USHORT count = 0;

    if (caller)
    {
        frames[count++] = caller;
    }

    count = (USHORT)(count + RtlCaptureStackBackTrace(2, 10, frames + count, NULL));
    char text[480];
    int at = wsprintfA(text, "%s stack:", what);

    for (USHORT i = 0; i < count && at < 400; i++)
    {
        HMODULE mod = NULL;
        char name[MAX_PATH] = "?";

        GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)frames[i], &mod);

        if (mod)
        {
            GetModuleFileNameA(mod, name, MAX_PATH);
        }

        const char* shortName = name;

        for (const char* p = name; *p; p++)
        {
            if (*p == '\\')
            {
                shortName = p + 1;
            }
        }

        at += wsprintfA(text + at, " %s+%lX", shortName, (ULONG)((BYTE*)frames[i] - (BYTE*)mod));
    }

    if (hostLog)
    {
        hostLog(text);
    }
}

HRESULT Device::CreateTexture(UINT w, UINT h, UINT levels, DWORD usage, D3DFORMAT f, D3DPOOL pool, IDirect3DTexture9** out, HANDLE*)
{
    static ULONG calls;

    calls++;

    // первые 40 вызовов и каждый с номером-степенью двойки: параметры и стек
    if (calls <= 40 || (calls & (calls - 1)) == 0)
    {
        char what[160];
        wsprintfA(what, "CreateTexture #%lu %ux%u lev %u usage %lX fmt %lu pool %lu", calls, w, h, levels, usage, (ULONG)f, (ULONG)pool);
        LogCaller(what, _ReturnAddress());
    }

    if (!out || !w || !h || !SvgaFormat(f))
    {
        return D3DERR_INVALIDCALL;
    }

    Texture* t = new Texture();
    t->refs = 1;

    HRESULT hr = t->t.Init(this, w, h, levels, 1, usage, f, pool);

    if (FAILED(hr))
    {
        static ULONG refused;

        if (refused++ < 4)
        {
            char what[160];
            wsprintfA(what, "CreateTexture #%lu: out of video memory (used %lu KB of %lu KB)", calls, (ULONG)vramUsed >> 10, VramBudget >> 10);
            LogCaller(what, _ReturnAddress());
        }

        delete t;
        *out = NULL;
        return hr;
    }

    *out = t;
    return D3D_OK;
}

UINT Device::GetAvailableTextureMem()
{
    // как у настоящих драйверов: свободное, округлённое вниз до мегабайта
    ULONG used = (ULONG)vramUsed;
    return used < VramBudget ? (VramBudget - used) & ~0xFFFFFu : 0;
}

HRESULT Device::CreateCubeTexture(UINT edge, UINT levels, DWORD usage, D3DFORMAT f, D3DPOOL pool, IDirect3DCubeTexture9** out, HANDLE*)
{
    if (!out || !edge || !SvgaFormat(f))
    {
        return D3DERR_INVALIDCALL;
    }

    CubeTexture* t = new CubeTexture();
    t->refs = 1;

    HRESULT hr = t->t.Init(this, edge, edge, levels, 6, usage, f, pool);

    if (FAILED(hr))
    {
        delete t;
        *out = NULL;
        return hr;
    }

    *out = t;
    return D3D_OK;
}

// ============================================================
// блоки состояний
// ============================================================

// ссылочные поля State: текстуры, потоки (vb), индексы, описание, шейдеры
static IUnknown** RefAt(State& s, ULONG word)
{
    ULONG byte = word * 4;
    BYTE* base = (BYTE*)&s;

    if (byte < sizeof(s.tex))
    {
        return (IUnknown**)(base + byte);
    }

    if (byte >= (ULONG)((BYTE*)s.stream - base) && byte < (ULONG)((BYTE*)(s.stream + NumStreams) - base))
    {
        ULONG within = (byte - (ULONG)((BYTE*)s.stream - base)) % sizeof(Stream);
        return within == 0 ? (IUnknown**)(base + byte) : NULL;
    }

    if (byte == (ULONG)((BYTE*)&s.ib - base) || byte == (ULONG)((BYTE*)&s.decl - base) || byte == (ULONG)((BYTE*)&s.vs - base) ||
        byte == (ULONG)((BYTE*)&s.ps - base))
    {
        return (IUnknown**)(base + byte);
    }

    return NULL;
}

void StateBlock::Destroy()
{
    for (ULONG w = 0; w < StateWords; w++)
    {
        IUnknown** r = RefAt(s, w);

        if (r && *r)
        {
            (*r)->Release();
            *r = NULL;
        }
    }
}

// блок <- текущее состояние (по маске)
HRESULT StateBlock::Capture()
{
    State& cur = dev->st;
    ULONG* to = (ULONG*)&s;
    const ULONG* from = (const ULONG*)&cur;

    for (ULONG w = 0; w < StateWords; w++)
    {
        if (!mask.Has(w))
        {
            continue;
        }

        IUnknown** r = RefAt(s, w);

        if (r)
        {
            IUnknown* p = *RefAt(cur, w);
            if (p) p->AddRef();
            if (*r) (*r)->Release();
            *r = p;
        }
        else
        {
            to[w] = from[w];
        }
    }

    return D3D_OK;
}

// текущее состояние <- блок (по маске), затем всё — карте
HRESULT StateBlock::Apply()
{
    State& cur = dev->st;
    ULONG* to = (ULONG*)&cur;
    const ULONG* from = (const ULONG*)&s;

    for (ULONG w = 0; w < StateWords; w++)
    {
        if (!mask.Has(w))
        {
            continue;
        }

        IUnknown** r = RefAt(cur, w);

        if (r)
        {
            dev->SetRef(r, *RefAt(s, w));
        }
        else
        {
            to[w] = from[w];
        }
    }

    dev->SendAll();
    return D3D_OK;
}

HRESULT Device::CreateStateBlock(D3DSTATEBLOCKTYPE, IDirect3DStateBlock9** out)
{
    if (!out)
    {
        return D3DERR_INVALIDCALL;
    }

    StateBlock* b = new StateBlock();
    b->refs = 1;
    b->dev = this;

    for (ULONG i = 0; i < sizeof(b->mask.bits) / 4; i++)
    {
        b->mask.bits[i] = 0xFFFFFFFF;
    }

    b->Capture();
    *out = b;
    return D3D_OK;
}

HRESULT Device::BeginStateBlock()
{
    if (recording)
    {
        return D3DERR_INVALIDCALL;
    }

    rec = new StateBlock();
    rec->refs = 1;
    rec->dev = this;
    recording = true;
    return D3D_OK;
}

HRESULT Device::EndStateBlock(IDirect3DStateBlock9** out)
{
    if (!recording || !out)
    {
        return D3DERR_INVALIDCALL;
    }

    recording = false;
    *out = rec;
    rec = NULL;
    return D3D_OK;
}

// ============================================================
// IDirect3D9 и точки входа
// ============================================================

typedef IDirect3D9* (WINAPI* CreateFn)(UINT);

static HMODULE systemD3d9;

static IDirect3D9* SystemDirect3D(UINT sdk)
{
    if (!systemD3d9)
    {
        char path[MAX_PATH];
        GetSystemDirectoryA(path, MAX_PATH);
        lstrcatA(path, "\\d3d9.dll");
        systemD3d9 = LoadLibraryA(path);
    }

    CreateFn create = systemD3d9 ? (CreateFn)GetProcAddress(systemD3d9, "Direct3DCreate9") : NULL;
    return create ? create(sdk) : NULL;
}

extern "C" IDirect3D9* WINAPI Direct3DCreate9(UINT sdk)
{
    if (!Gpu::Init())
    {
        Log("Direct3DCreate9: system d3d9.dll");
        return SystemDirect3D(sdk);
    }

    Direct3D* d = new Direct3D();
    d->refs = 1;
    Log("Direct3DCreate9(%lu): Dimobox GPU", sdk);
    return d;
}

extern "C" HRESULT WINAPI Direct3DCreate9Ex(UINT, IDirect3D9Ex** out)
{
    if (out) *out = NULL;
    return D3DERR_NOTAVAILABLE;
}

extern "C" int WINAPI D3DPERF_BeginEvent(D3DCOLOR, LPCWSTR) { return 0; }
extern "C" int WINAPI D3DPERF_EndEvent() { return 0; }
extern "C" void WINAPI D3DPERF_SetMarker(D3DCOLOR, LPCWSTR) {}
extern "C" void WINAPI D3DPERF_SetRegion(D3DCOLOR, LPCWSTR) {}
extern "C" BOOL WINAPI D3DPERF_QueryRepeatFrame() { return FALSE; }
extern "C" void WINAPI D3DPERF_SetOptions(DWORD) {}
extern "C" DWORD WINAPI D3DPERF_GetStatus() { return 0; }
extern "C" void* WINAPI Direct3DShaderValidatorCreate9() { return NULL; }
extern "C" void WINAPI DebugSetMute() {}

extern "C" BOOL WINAPI DllMain(HINSTANCE, DWORD, LPVOID)
{
    return TRUE;
}
