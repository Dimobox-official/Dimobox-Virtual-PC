/*
 * Dimobox GPU — драйвер экрана (XPDM, GDI) для Windows 2000, XP, 2003, Vista, 7 (x86 и x64).
 * Кадр — линейная видеопамять (GDI рисует в неё сам), копирование экран->экран и заливка — командами
 * кольца карты (выполняются на хосте), курсор — аппаратный (ARGB).
 */
#include <stddef.h>
#include <stdarg.h>
#include <windef.h>
#include <wingdi.h>
#include <winddi.h>
#include <devioctl.h>
#include <ntddvdeo.h>

/* запись порта (в ядре разрешена); intrin.h в WDK 7.1 для драйверов экрана нет */
void __outdword(unsigned short port, unsigned long value);
#pragma intrinsic(__outdword)

#include "..\..\common\dimobox_gpu.h"

#define SYSTM_LOGFONT {16,7,0,0,700,0,0,0,ANSI_CHARSET,OUT_DEFAULT_PRECIS,CLIP_DEFAULT_PRECIS,DEFAULT_QUALITY,VARIABLE_PITCH | FF_DONTCARE,L"System"}
#define HELVE_LOGFONT {12,9,0,0,400,0,0,0,ANSI_CHARSET,OUT_DEFAULT_PRECIS,CLIP_STROKE_PRECIS,PROOF_QUALITY,VARIABLE_PITCH | FF_DONTCARE,L"MS Sans Serif"}
#define COURI_LOGFONT {12,9,0,0,400,0,0,0,ANSI_CHARSET,OUT_DEFAULT_PRECIS,CLIP_STROKE_PRECIS,PROOF_QUALITY,FIXED_PITCH | FF_DONTCARE, L"Courier"}

#define CURSOR_MAX 64

typedef struct _PDEV
{
    HANDLE driver;              /* мини-порт */
    HDEV hdev;
    HSURF surface;
    HPALETTE palette;
    ULONG mode;                 /* номер режима мини-порта */
    ULONG width, height, bpp, stride;
    ULONG red, green, blue;
    BYTE* vram;                 /* вся видеопамять (кадр с нуля, кольцо в конце) */
    DIMOBOX_INFO info;
    volatile ULONG* ring;
    ULONG tail;                 /* байты от начала кольца, куда писать */
    ULONG pending;              /* записано, но не отдано карте */
    ULONG cursor[CURSOR_MAX * CURSOR_MAX];
} PDEV, *PPDEV;


/* ---- кольцо команд ---- */

static void RingFlush(PPDEV p)
{
    if (p->pending)
    {
        /* карта выполняет всё до хвоста прямо во время записи порта */
        __outdword((USHORT)(p->info.ioPort + DGPU_PORT_DOORBELL), p->tail);
        p->pending = 0;
    }
}

static void RingPut(PPDEV p, ULONG value)
{
    p->ring[(p->tail & (p->info.ringSize - 1)) / 4] = value;
    p->tail = (p->tail + 4) & (p->info.ringSize - 1);
    p->pending += 4;
}

/* место под команду из words слов */
static void RingReserve(PPDEV p, ULONG words)
{
    if (p->pending + words * 4 + 64 > p->info.ringSize)
    {
        RingFlush(p);
    }
}


/* ---- режимы ---- */

static ULONG QueryModes(HANDLE driver, VIDEO_MODE_INFORMATION** modes)
{
    VIDEO_NUM_MODES num;
    ULONG returned;

    if (EngDeviceIoControl(driver, IOCTL_VIDEO_QUERY_NUM_AVAIL_MODES, NULL, 0, &num, sizeof(num), &returned) ||
        num.NumModes == 0 || num.ModeInformationLength != sizeof(VIDEO_MODE_INFORMATION))
    {
        return 0;
    }

    *modes = (VIDEO_MODE_INFORMATION*)EngAllocMem(FL_ZERO_MEMORY, num.NumModes * sizeof(VIDEO_MODE_INFORMATION), 'xbmD');

    if (!*modes)
    {
        return 0;
    }

    if (EngDeviceIoControl(driver, IOCTL_VIDEO_QUERY_AVAIL_MODES, NULL, 0, *modes,
        num.NumModes * sizeof(VIDEO_MODE_INFORMATION), &returned))
    {
        EngFreeMem(*modes);
        *modes = NULL;
        return 0;
    }

    return num.NumModes;
}


static BOOL PickMode(PPDEV p, DEVMODEW* dm)
{
    VIDEO_MODE_INFORMATION* modes = NULL;
    ULONG count = QueryModes(p->driver, &modes), i, found = (ULONG)-1;

    for (i = 0; i < count; i++)
    {
        if ((dm->dmPelsWidth == 0 || modes[i].VisScreenWidth == dm->dmPelsWidth) &&
            (dm->dmPelsHeight == 0 || modes[i].VisScreenHeight == dm->dmPelsHeight) &&
            (dm->dmBitsPerPel == 0 || modes[i].BitsPerPlane == dm->dmBitsPerPel))
        {
            found = i;
            break;
        }
    }

    /* запрошенного нет (сменили видеокарту) — 1024x768x32 или первый */
    if (found == (ULONG)-1)
    {
        for (i = 0; i < count && found == (ULONG)-1; i++)
        {
            if (modes[i].VisScreenWidth == 1024 && modes[i].VisScreenHeight == 768 && modes[i].BitsPerPlane == 32)
            {
                found = i;
            }
        }

        if (found == (ULONG)-1 && count)
        {
            found = 0;
        }
    }

    if (found != (ULONG)-1)
    {
        p->mode = modes[found].ModeIndex;
        p->width = modes[found].VisScreenWidth;
        p->height = modes[found].VisScreenHeight;
        p->bpp = modes[found].BitsPerPlane;
        p->stride = modes[found].ScreenStride;
        p->red = modes[found].RedMask;
        p->green = modes[found].GreenMask;
        p->blue = modes[found].BlueMask;
    }

    if (modes)
    {
        EngFreeMem(modes);
    }

    return found != (ULONG)-1;
}


static const DEVINFO baseDevInfo =
{
    GCAPS_OPAQUERECT | GCAPS_LAYERED | GCAPS_WINDINGFILL | GCAPS_GEOMETRICWIDE,
    SYSTM_LOGFONT, HELVE_LOGFONT, COURI_LOGFONT,
    0, 0, 8, 8, 0
};


DHPDEV APIENTRY DrvEnablePDEV(DEVMODEW* dm, LPWSTR logAddress, ULONG patterns, HSURF* patternSurfaces, ULONG cjGdiInfo,
    ULONG* gdiInfoOut, ULONG cjDevInfo, DEVINFO* devInfoOut, HDEV hdev, LPWSTR deviceName, HANDLE driver)
{
    GDIINFO gi;
    DEVINFO di;
    PPDEV p;

    UNREFERENCED_PARAMETER(logAddress);
    UNREFERENCED_PARAMETER(patterns);
    UNREFERENCED_PARAMETER(patternSurfaces);
    UNREFERENCED_PARAMETER(hdev);
    UNREFERENCED_PARAMETER(deviceName);

    p = (PPDEV)EngAllocMem(FL_ZERO_MEMORY, sizeof(PDEV), 'xbmD');

    if (!p)
    {
        return NULL;
    }

    p->driver = driver;

    if (!PickMode(p, dm))
    {
        EngFreeMem(p);
        return NULL;
    }

    RtlZeroMemory(&gi, sizeof(gi));
    gi.ulVersion = GDI_DRIVER_VERSION;
    gi.ulTechnology = DT_RASDISPLAY;
    gi.ulHorzSize = 320;
    gi.ulVertSize = 240;
    gi.ulHorzRes = p->width;
    gi.ulVertRes = p->height;
    gi.cBitsPixel = p->bpp;
    gi.cPlanes = 1;
    gi.ulVRefresh = 60;
    gi.ulBltAlignment = 0;          /* копирование экран->экран быстрое: окна можно не выравнивать */
    gi.ulLogPixelsX = dm->dmLogPixels ? dm->dmLogPixels : 96;
    gi.ulLogPixelsY = gi.ulLogPixelsX;
    gi.flTextCaps = TC_RA_ABLE;
    gi.ulDACRed = 8;
    gi.ulDACGreen = 8;
    gi.ulDACBlue = 8;
    gi.ulAspectX = 0x24;
    gi.ulAspectY = 0x24;
    gi.ulAspectXY = 0x33;
    gi.xStyleStep = 1;
    gi.yStyleStep = 1;
    gi.denStyleStep = 3;
    gi.ciDevice.Red.x = 6700;
    gi.ciDevice.Red.y = 3300;
    gi.ciDevice.Green.x = 2100;
    gi.ciDevice.Green.y = 7100;
    gi.ciDevice.Blue.x = 1400;
    gi.ciDevice.Blue.y = 800;
    gi.ciDevice.AlignmentWhite.x = 3127;
    gi.ciDevice.AlignmentWhite.y = 3290;
    gi.ciDevice.RedGamma = 20000;
    gi.ciDevice.GreenGamma = 20000;
    gi.ciDevice.BlueGamma = 20000;
    gi.ulPrimaryOrder = PRIMARY_ORDER_CBA;
    gi.ulHTPatternSize = HT_PATSIZE_4x4_M;
    gi.flHTFlags = HT_FLAG_ADDITIVE_PRIMS;
    gi.ulNumColors = (ULONG)-1;
    gi.ulNumPalReg = 0;
    gi.ulHTOutputFormat = p->bpp == 16 ? HT_FORMAT_16BPP : HT_FORMAT_32BPP;
    gi.ulPhysicalPixelCharacteristics = PPC_DEFAULT;
    gi.ulPhysicalPixelGamma = PPG_DEFAULT;

    di = baseDevInfo;
    di.iDitherFormat = p->bpp == 16 ? BMF_16BPP : BMF_32BPP;
#if (NTDDI_VERSION >= NTDDI_WINXP)
    di.flGraphicsCaps2 = GCAPS2_ALPHACURSOR;
#endif
#if (NTDDI_VERSION >= NTDDI_VISTA)
    di.flGraphicsCaps2 |= GCAPS2_INCLUDEAPIBITMAPS | GCAPS2_EXCLUDELAYERED;
#endif

    p->palette = EngCreatePalette(PAL_BITFIELDS, 0, NULL, p->red, p->green, p->blue);

    if (!p->palette)
    {
        EngFreeMem(p);
        return NULL;
    }

    di.hpalDefault = p->palette;

    RtlCopyMemory(gdiInfoOut, &gi, cjGdiInfo < sizeof(gi) ? cjGdiInfo : sizeof(gi));
    RtlCopyMemory(devInfoOut, &di, cjDevInfo < sizeof(di) ? cjDevInfo : sizeof(di));

    return (DHPDEV)p;
}


VOID APIENTRY DrvCompletePDEV(DHPDEV dhpdev, HDEV hdev)
{
    ((PPDEV)dhpdev)->hdev = hdev;
}


VOID APIENTRY DrvDisablePDEV(DHPDEV dhpdev)
{
    PPDEV p = (PPDEV)dhpdev;

    if (p->palette)
    {
        EngDeletePalette(p->palette);
    }

    EngFreeMem(p);
}


static BOOL SetHardwareMode(PPDEV p)
{
    VIDEO_MODE mode;
    ULONG returned;

    mode.RequestedMode = p->mode;

    return EngDeviceIoControl(p->driver, IOCTL_VIDEO_SET_CURRENT_MODE, &mode, sizeof(mode), NULL, 0, &returned) == 0;
}


HSURF APIENTRY DrvEnableSurface(DHPDEV dhpdev)
{
    PPDEV p = (PPDEV)dhpdev;
    VIDEO_MEMORY request;
    VIDEO_MEMORY_INFORMATION memory;
    ULONG returned;
    SIZEL size;
    HSURF surface;

    if (!SetHardwareMode(p))
    {
        return NULL;
    }

    if (EngDeviceIoControl(p->driver, IOCTL_DIMOBOX_QUERY_INFO, NULL, 0, &p->info, sizeof(p->info), &returned))
    {
        return NULL;
    }

    request.RequestedVirtualAddress = NULL;

    if (EngDeviceIoControl(p->driver, IOCTL_VIDEO_MAP_VIDEO_MEMORY, &request, sizeof(request), &memory, sizeof(memory), &returned))
    {
        return NULL;
    }

    p->vram = (BYTE*)memory.FrameBufferBase;
    p->ring = (volatile ULONG*)(p->vram + p->info.ringOffset);
    p->tail = 0;
    p->pending = 0;

    size.cx = p->width;
    size.cy = p->height;
    surface = (HSURF)EngCreateBitmap(size, (LONG)p->stride, p->bpp == 16 ? BMF_16BPP : BMF_32BPP, BMF_TOPDOWN, p->vram);

    if (!surface)
    {
        return NULL;
    }

    if (!EngAssociateSurface(surface, p->hdev, HOOK_BITBLT | HOOK_COPYBITS))
    {
        EngDeleteSurface(surface);
        return NULL;
    }

    p->surface = surface;

    return surface;
}


VOID APIENTRY DrvDisableSurface(DHPDEV dhpdev)
{
    PPDEV p = (PPDEV)dhpdev;
    VIDEO_MEMORY memory;
    ULONG returned;

    if (p->surface)
    {
        EngDeleteSurface(p->surface);
        p->surface = NULL;
    }

    if (p->vram)
    {
        memory.RequestedVirtualAddress = p->vram;
        EngDeviceIoControl(p->driver, IOCTL_VIDEO_UNMAP_VIDEO_MEMORY, &memory, sizeof(memory), NULL, 0, &returned);
        p->vram = NULL;
        p->ring = NULL;
    }
}


BOOL APIENTRY DrvAssertMode(DHPDEV dhpdev, BOOL enable)
{
    PPDEV p = (PPDEV)dhpdev;
    ULONG returned;

    if (enable)
    {
        /* SET_MODE сбрасывает кольцо: начинаем с нуля */
        p->tail = 0;
        p->pending = 0;
        return SetHardwareMode(p);
    }

    RingFlush(p);

    return EngDeviceIoControl(p->driver, IOCTL_VIDEO_RESET_DEVICE, NULL, 0, NULL, 0, &returned) == 0;
}


ULONG APIENTRY DrvGetModes(HANDLE driver, ULONG cjSize, DEVMODEW* dm)
{
    VIDEO_MODE_INFORMATION* modes = NULL;
    ULONG count = QueryModes(driver, &modes), i;

    if (!dm)
    {
        if (modes)
        {
            EngFreeMem(modes);
        }

        return count * sizeof(DEVMODEW);
    }

    if (cjSize < count * sizeof(DEVMODEW))
    {
        count = cjSize / sizeof(DEVMODEW);
    }

    for (i = 0; i < count; i++)
    {
        RtlZeroMemory(&dm[i], sizeof(DEVMODEW));
        RtlCopyMemory(dm[i].dmDeviceName, L"dimobox", sizeof(L"dimobox"));
        dm[i].dmSpecVersion = DM_SPECVERSION;
        dm[i].dmDriverVersion = DM_SPECVERSION;
        dm[i].dmSize = sizeof(DEVMODEW);
        dm[i].dmBitsPerPel = modes[i].BitsPerPlane;
        dm[i].dmPelsWidth = modes[i].VisScreenWidth;
        dm[i].dmPelsHeight = modes[i].VisScreenHeight;
        dm[i].dmDisplayFrequency = modes[i].Frequency;
        dm[i].dmFields = DM_BITSPERPEL | DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY | DM_DISPLAYFLAGS;
    }

    if (modes)
    {
        EngFreeMem(modes);
    }

    return count * sizeof(DEVMODEW);
}


/* ---- ускорение ---- */

static BOOL IsScreen(PPDEV* out, SURFOBJ* so)
{
    if (so && so->iType == STYPE_BITMAP && so->dhpdev && so->hsurf == ((PPDEV)so->dhpdev)->surface)
    {
        *out = (PPDEV)so->dhpdev;
        return (*out)->ring != NULL;
    }

    return FALSE;
}


static BOOL Intersect(RECTL* r, const RECTL* a, const RECTL* b)
{
    r->left = a->left > b->left ? a->left : b->left;
    r->top = a->top > b->top ? a->top : b->top;
    r->right = a->right < b->right ? a->right : b->right;
    r->bottom = a->bottom < b->bottom ? a->bottom : b->bottom;

    return r->left < r->right && r->top < r->bottom;
}


static void PutCopy(PPDEV p, const RECTL* r, LONG dx, LONG dy)
{
    RingReserve(p, 7);
    RingPut(p, DGPU_CMD(DGPU_CMD_COPY, 7));
    RingPut(p, (ULONG)(r->left + dx));
    RingPut(p, (ULONG)(r->top + dy));
    RingPut(p, (ULONG)r->left);
    RingPut(p, (ULONG)r->top);
    RingPut(p, (ULONG)(r->right - r->left));
    RingPut(p, (ULONG)(r->bottom - r->top));
}


static void PutFill(PPDEV p, const RECTL* r, ULONG color)
{
    RingReserve(p, 6);
    RingPut(p, DGPU_CMD(DGPU_CMD_FILL, 6));
    RingPut(p, (ULONG)r->left);
    RingPut(p, (ULONG)r->top);
    RingPut(p, (ULONG)(r->right - r->left));
    RingPut(p, (ULONG)(r->bottom - r->top));
    RingPut(p, color);
}


typedef struct _CLIPRECTS
{
    ULONG c;
    RECTL arcl[16];
} CLIPRECTS;


/* src — левый верхний угол источника для prclDst (NULL — заливка цветом color) */
static void Accelerate(PPDEV p, CLIPOBJ* clip, RECTL* dst, POINTL* src, ULONG color)
{
    RECTL bound = { 0, 0, 0, 0 }, r, screen;
    LONG dx = src ? src->x - dst->left : 0, dy = src ? src->y - dst->top : 0;
    ULONG i;

    screen.left = 0;
    screen.top = 0;
    screen.right = (LONG)p->width;
    screen.bottom = (LONG)p->height;

    if (!clip || clip->iDComplexity == DC_TRIVIAL)
    {
        if (Intersect(&r, dst, &screen))
        {
            if (src)
            {
                PutCopy(p, &r, dx, dy);
            }
            else
            {
                PutFill(p, &r, color);
            }
        }
    }
    else if (clip->iDComplexity == DC_RECT)
    {
        if (Intersect(&bound, dst, &clip->rclBounds) && Intersect(&r, &bound, &screen))
        {
            if (src)
            {
                PutCopy(p, &r, dx, dy);
            }
            else
            {
                PutFill(p, &r, color);
            }
        }
    }
    else
    {
        CLIPRECTS e;
        BOOL more;
        ULONG direction = CD_ANY;

        /* перекрытие: идём так, чтобы не затереть ещё не скопированное */
        if (src)
        {
            direction = dy < 0 ? (dx < 0 ? CD_LEFTUP : CD_RIGHTUP) : (dx < 0 ? CD_LEFTDOWN : CD_RIGHTDOWN);
        }

        CLIPOBJ_cEnumStart(clip, FALSE, CT_RECTANGLES, direction, 0);

        do
        {
            more = CLIPOBJ_bEnum(clip, sizeof(e), (ULONG*)&e);

            for (i = 0; i < e.c; i++)
            {
                if (Intersect(&bound, dst, &e.arcl[i]) && Intersect(&r, &bound, &screen))
                {
                    if (src)
                    {
                        PutCopy(p, &r, dx, dy);
                    }
                    else
                    {
                        PutFill(p, &r, color);
                    }
                }
            }
        } while (more);
    }

    RingFlush(p);
}


static BOOL TrivialXlate(XLATEOBJ* xlo)
{
    return !xlo || (xlo->flXlate & XO_TRIVIAL);
}


BOOL APIENTRY DrvBitBlt(SURFOBJ* dst, SURFOBJ* src, SURFOBJ* mask, CLIPOBJ* clip, XLATEOBJ* xlo, RECTL* rDst, POINTL* pSrc,
    POINTL* pMask, BRUSHOBJ* brush, POINTL* pBrush, ROP4 rop4)
{
    PPDEV p = NULL, ps = NULL;

    if (IsScreen(&p, dst))
    {
        /* SRCCOPY экран->экран (перетаскивание окон, прокрутка) */
        if (rop4 == 0xCCCC && IsScreen(&ps, src) && ps == p && TrivialXlate(xlo) && pSrc)
        {
            Accelerate(p, clip, rDst, pSrc, 0);
            return TRUE;
        }

        /* заливка сплошным цветом: PATCOPY, чёрный, белый */
        if (rop4 == 0xF0F0 && brush && brush->iSolidColor != 0xFFFFFFFF)
        {
            Accelerate(p, clip, rDst, NULL, brush->iSolidColor);
            return TRUE;
        }

        if (rop4 == 0x0000 || rop4 == 0xFFFF)
        {
            Accelerate(p, clip, rDst, NULL, rop4 ? (p->bpp == 16 ? 0xFFFF : 0xFFFFFF) : 0);
            return TRUE;
        }
    }

    /* остальное рисует GDI прямо в видеопамять (все наши команды к этому моменту уже выполнены) */
    return EngBitBlt(dst, src, mask, clip, xlo, rDst, pSrc, pMask, brush, pBrush, rop4);
}


BOOL APIENTRY DrvCopyBits(SURFOBJ* dst, SURFOBJ* src, CLIPOBJ* clip, XLATEOBJ* xlo, RECTL* rDst, POINTL* pSrc)
{
    PPDEV p = NULL, ps = NULL;

    if (IsScreen(&p, dst) && IsScreen(&ps, src) && ps == p && TrivialXlate(xlo) && pSrc)
    {
        Accelerate(p, clip, rDst, pSrc, 0);
        return TRUE;
    }

    return EngCopyBits(dst, src, clip, xlo, rDst, pSrc);
}


/* ---- аппаратный курсор ---- */

static void CursorMove(PPDEV p, LONG x, LONG y)
{
    if (!p->ring)
    {
        return;
    }

    RingReserve(p, 4);
    RingPut(p, DGPU_CMD(DGPU_CMD_CURSOR_MOVE, 4));
    RingPut(p, (ULONG)(x < 0 ? 0 : x));
    RingPut(p, (ULONG)(y < 0 ? 0 : y));
    RingPut(p, x == -1 ? 0 : 1);
    RingFlush(p);
}


VOID APIENTRY DrvMovePointer(SURFOBJ* so, LONG x, LONG y, RECTL* prcl)
{
    UNREFERENCED_PARAMETER(prcl);
    CursorMove((PPDEV)so->dhpdev, x, y);
}


static ULONG MaskBit(SURFOBJ* m, ULONG x, ULONG y)
{
    BYTE* row = (BYTE*)m->pvScan0 + (LONG)y * m->lDelta;

    return (row[x >> 3] >> (7 - (x & 7))) & 1;
}


ULONG APIENTRY DrvSetPointerShape(SURFOBJ* so, SURFOBJ* mask, SURFOBJ* color, XLATEOBJ* xlo, LONG xHot, LONG yHot, LONG x,
    LONG y, RECTL* prcl, FLONG fl)
{
    PPDEV p = (PPDEV)so->dhpdev;
    ULONG w, h, i, j, n;

    UNREFERENCED_PARAMETER(xlo);
    UNREFERENCED_PARAMETER(prcl);

    if (!p->ring)
    {
        return SPS_DECLINE;
    }

    /* убрать курсор */
    if (!mask && !color)
    {
        CursorMove(p, -1, -1);
        return SPS_ACCEPT_NOEXCLUDE;
    }

    if (color)
    {
        w = (ULONG)color->sizlBitmap.cx;
        h = (ULONG)color->sizlBitmap.cy;

        if (color->iBitmapFormat != BMF_32BPP)
        {
            return SPS_DECLINE;
        }
    }
    else
    {
        w = (ULONG)mask->sizlBitmap.cx;
        h = (ULONG)mask->sizlBitmap.cy / 2;
    }

    if (w == 0 || h == 0 || w > CURSOR_MAX || h > CURSOR_MAX)
    {
        return SPS_DECLINE;
    }

    for (j = 0; j < h; j++)
    {
        for (i = 0; i < w; i++)
        {
            ULONG c;

            if (color)
            {
                c = ((ULONG*)((BYTE*)color->pvScan0 + (LONG)j * color->lDelta))[i];

                /* без альфы: прозрачность — по маске AND */
                if (!(fl & SPS_ALPHA))
                {
                    c = (mask && MaskBit(mask, i, j) && (c & 0xFFFFFF) == 0) ? 0 : (c | 0xFF000000);
                }
            }
            else
            {
                ULONG a = MaskBit(mask, i, j), xr = MaskBit(mask, i, j + h);

                /* AND=1 XOR=0 — прозрачно; 0/0 — чёрный; 0/1 — белый; 1/1 (инверсия) — чёрный */
                c = a && !xr ? 0 : (!a && xr ? 0xFFFFFFFF : 0xFF000000);
            }

            p->cursor[j * w + i] = c;
        }
    }

    n = 5 + w * h;
    RingFlush(p);
    RingReserve(p, n);
    RingPut(p, DGPU_CMD(DGPU_CMD_CURSOR_DEFINE, n));
    RingPut(p, w);
    RingPut(p, h);
    RingPut(p, (ULONG)xHot);
    RingPut(p, (ULONG)yHot);

    for (i = 0; i < w * h; i++)
    {
        RingPut(p, p->cursor[i]);
    }

    RingFlush(p);
    CursorMove(p, x, y);

    return SPS_ACCEPT_NOEXCLUDE;
}


/* ---- 3D из программы гостя: ExtEscape (коды и правила — common\dimobox_gpu.h) ---- */

/* рабочая область: видеопамять от конца кадра (с запасом до 64 КБ) до кольца, не больше 16 МБ */
static void Scratch(PPDEV p, ULONG* offset, ULONG* size)
{
    ULONG start = (p->stride * p->height + 0xFFFF) & ~0xFFFFUL;

    *offset = 0;
    *size = 0;

    if (start < p->info.ringOffset)
    {
        *offset = start;
        *size = p->info.ringOffset - start;

        if (*size > 16UL * 1024 * 1024)
        {
            *size = 16UL * 1024 * 1024;
        }
    }
}

/* ссылка команды на память гостя: только видеопамять внутри рабочей области */
static BOOL GmrOk(PPDEV p, ULONG gmr, ULONG offset, ULONG length)
{
    ULONG so, ss;

    Scratch(p, &so, &ss);

    return gmr == DGPU_GMR_VRAM && ss && offset >= so && length <= ss && offset - so <= ss - length;
}

/* проверить команды: 0 — можно, иначе номер плохого слова + 1 */
static ULONG CheckCommands(PPDEV p, const ULONG* w, ULONG count)
{
    ULONG i = 0;

    while (i < count)
    {
        ULONG op = w[i] & 0xFFFF, words = w[i] >> 16;

        if (words == 0 || words > count - i || words * 4 + 64 > p->info.ringSize)
        {
            return i + 1;
        }

        if (op == DGPU_CMD_3D)
        {
            ULONG id, n;
            const ULONG* b;

            if (words < 2)
            {
                return i + 1;
            }

            id = w[i + 1];
            b = w + i + 2;
            n = words - 2;

            if (id < 1040 || id >= 2000)
            {
                return i + 2;
            }

            /* SURFACE_DMA: guest {gmr, offset, pitch}, host {sid, face, mip}, направление, прямоугольники
               {x,y,z,w,h,d,srcx,srcy,srcz}: всё, что читается или пишется в памяти гостя, — в рабочей области */
            if (id == 1044)
            {
                ULONG k, boxes;

                if (n < 7)
                {
                    return i + 1;
                }

                boxes = (n - 7) / 9;

                for (k = 0; k < boxes; k++)
                {
                    const ULONG* c = b + 7 + k * 9;
                    ULONG last;

                    /* последняя строка: offset + (srcy + h - 1) * pitch + (srcx + w) * 16 (с запасом на 16 байт/точку) */
                    if (c[4] == 0 || c[3] == 0 || c[4] > 16384 || c[3] > 16384 || c[6] > 16384 || c[7] > 16384 ||
                        b[2] > 65536)
                    {
                        return i + 3 + 7 + k * 9;
                    }

                    last = (c[7] + c[4] - 1) * b[2] + (c[6] + c[3]) * 16;

                    if (!GmrOk(p, b[0], b[1], last))
                    {
                        return i + 3;
                    }
                }
            }
            else if (id == 1066 || id == 1067)
            {
                /* END_QUERY / WAIT_FOR_QUERY: cid, тип, {gmr, смещение} — результат 12 байт */
                if (n < 4 || !GmrOk(p, b[2], b[3], 12))
                {
                    return i + 3;
                }
            }
        }
        else if (op != DGPU_CMD_NOP && op != DGPU_CMD_UPDATE && op != DGPU_CMD_FENCE)
        {
            return i + 1;
        }

        i += words;
    }

    return 0;
}


ULONG APIENTRY DrvEscape(SURFOBJ* so, ULONG code, ULONG cjIn, PVOID in, ULONG cjOut, PVOID out)
{
    PPDEV p = so ? (PPDEV)so->dhpdev : NULL;

    if (!p || !p->vram)
    {
        return 0;
    }

    switch (code)
    {
    case QUERYESCSUPPORT:
        if (cjIn < sizeof(ULONG) || !in)
        {
            return 0;
        }
        code = *(const ULONG*)in;
        return (code == DGPU_ESC_QUERY || code == DGPU_ESC_WRITE || code == DGPU_ESC_SUBMIT || code == DGPU_ESC_READ) &&
            (p->info.caps & DGPU_CAP_3D) ? 1 : 0;

    case DGPU_ESC_QUERY:
    {
        DGPU_ESC_INFO* info = (DGPU_ESC_INFO*)out;

        if (cjOut < sizeof(DGPU_ESC_INFO) || !out)
        {
            return (ULONG)-1;
        }

        RtlZeroMemory(info, sizeof(*info));
        info->magic = DGPU_MAGIC;
        info->caps = p->info.caps;
        info->vramSize = p->info.vramSize;
        info->width = p->width;
        info->height = p->height;
        info->bpp = p->bpp;
        info->stride = p->stride;
        Scratch(p, &info->scratchOffset, &info->scratchSize);
        return 1;
    }

    case DGPU_ESC_WRITE:
    {
        ULONG so2, ss, offset, bytes;

        if (cjIn < sizeof(ULONG) || !in)
        {
            return (ULONG)-1;
        }

        Scratch(p, &so2, &ss);
        offset = *(const ULONG*)in;
        bytes = cjIn - sizeof(ULONG);

        if (!ss || offset > ss || bytes > ss - offset)
        {
            return (ULONG)-1;
        }

        RtlCopyMemory(p->vram + so2 + offset, (const BYTE*)in + sizeof(ULONG), bytes);
        return 1;
    }

    case DGPU_ESC_READ:
    {
        /* смещение, число байт -> байты рабочей области (после SURFACE_DMA в видеопамять) */
        ULONG so2, ss, offset, bytes;

        if (cjIn < 2 * sizeof(ULONG) || !in || !out)
        {
            return (ULONG)-1;
        }

        Scratch(p, &so2, &ss);
        offset = ((const ULONG*)in)[0];
        bytes = ((const ULONG*)in)[1];

        if (!ss || offset > ss || bytes > ss - offset || bytes > cjOut)
        {
            return (ULONG)-1;
        }

        RtlCopyMemory(out, p->vram + so2 + offset, bytes);
        return 1;
    }

    case DGPU_ESC_SUBMIT:
    {
        const ULONG* w = (const ULONG*)in;
        ULONG count = cjIn / 4, bad, i;

        if (!in || count == 0 || !(p->info.caps & DGPU_CAP_3D))
        {
            return (ULONG)-1;
        }

        bad = CheckCommands(p, w, count);

        if (cjOut >= sizeof(ULONG) && out)
        {
            *(ULONG*)out = bad;
        }

        if (bad)
        {
            return (ULONG)-1;
        }

        /* по командам: каждая целиком в кольце до звонка (длина уже проверена — меньше кольца) */
        i = 0;

        while (i < count)
        {
            ULONG words = w[i] >> 16, k;

            RingReserve(p, words);

            for (k = 0; k < words; k++)
            {
                RingPut(p, w[i + k]);
            }

            i += words;
        }

        RingFlush(p);
        return 1;
    }

    default:
        return 0;
    }
}


/* ---- точка входа ---- */

static DRVFN functions[] =
{
    { INDEX_DrvEnablePDEV, (PFN)DrvEnablePDEV },
    { INDEX_DrvCompletePDEV, (PFN)DrvCompletePDEV },
    { INDEX_DrvDisablePDEV, (PFN)DrvDisablePDEV },
    { INDEX_DrvEnableSurface, (PFN)DrvEnableSurface },
    { INDEX_DrvDisableSurface, (PFN)DrvDisableSurface },
    { INDEX_DrvAssertMode, (PFN)DrvAssertMode },
    { INDEX_DrvGetModes, (PFN)DrvGetModes },
    { INDEX_DrvBitBlt, (PFN)DrvBitBlt },
    { INDEX_DrvCopyBits, (PFN)DrvCopyBits },
    { INDEX_DrvSetPointerShape, (PFN)DrvSetPointerShape },
    { INDEX_DrvMovePointer, (PFN)DrvMovePointer },
    { INDEX_DrvEscape, (PFN)DrvEscape }
};


BOOL APIENTRY DrvEnableDriver(ULONG engineVersion, ULONG cj, DRVENABLEDATA* ded)
{
    UNREFERENCED_PARAMETER(engineVersion);

    if (cj < sizeof(DRVENABLEDATA))
    {
        return FALSE;
    }

    ded->pdrvfn = functions;
    ded->c = sizeof(functions) / sizeof(functions[0]);
    ded->iDriverVersion = DDI_DRIVER_VERSION_NT5;

    return TRUE;
}


VOID APIENTRY DrvDisableDriver(VOID)
{
}
