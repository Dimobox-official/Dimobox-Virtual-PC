/*
 * Dimobox GPU — драйвер Windows 8, 8.1, 10, 11 (x64): WDDM, «только дисплей» (KMDOD).
 * Режимы любых размеров, кадр в BAR0, перемещения окон — командой COPY кольца (выполняет хост),
 * изменённые прямоугольники — копированием в видеопамять, аппаратный курсор.
 * Рисует DWM/WARP процессором (как у стандартного драйвера Microsoft), 3D — позже.
 */
#define DXGKDDI_INTERFACE_VERSION 0x300E    /* DXGKDDI_INTERFACE_VERSION_WIN8: работает на 8, 8.1, 10, 11 */
#pragma warning(disable: 4996)               /* ExAllocatePoolWithTag, MmMapIoSpace: нужны ради Windows 8 */
#pragma warning(disable: 4201)

#include <ntddk.h>
#include <dispmprt.h>
#include <intrin.h>

#include "..\common\dimobox_gpu.h"

#define TAG 'xbmD'
#define CURSOR_MAX 64
#define MAX_MODES 40

typedef struct _DMODE
{
    ULONG width, height;
} DMODE;

typedef struct _DEV
{
    PDEVICE_OBJECT pdo;
    DXGKRNL_INTERFACE dx;
    PHYSICAL_ADDRESS frame;
    ULONG vramSize;
    PUCHAR fb;                  /* вся видеопамять */
    ULONG io;
    BOOLEAN started;
    KSPIN_LOCK lock;
    ULONG tail, pending;        /* кольцо: последние 64 КБ видеопамяти */
    ULONG width, height, pitch, offset;
    ULONG maxWidth, maxHeight;
    ULONG hostWidth, hostHeight;    /* размер окна хоста, под который собран список режимов */
    DXGK_DISPLAY_INFORMATION post;
    BOOLEAN havePost;
    ULONG presents;
    LONG hostChanged;           /* прерывание «окно хоста сменило размер» ждёт DPC */
    ULONG modeCount;
    DMODE modes[MAX_MODES];
    ULONG cursor[CURSOR_MAX * CURSOR_MAX];
} DEV, *PDEV;


/* ---- регистры и кольцо ---- */

#if defined(__clang__) && defined(_M_X64)
/* Clang 18 объявляет портовые функции WDK, но не подставляет IN/OUT.
 * Барьер компилятора сохраняет порядок записи в кольцо и звонка в порт. */
static __forceinline void PortWrite(USHORT port, ULONG value)
{
    __asm__ volatile ("outl %0, %w1" : : "a"(value), "d"(port) : "memory");
}

static __forceinline ULONG PortRead(USHORT port)
{
    ULONG value;
    __asm__ volatile ("inl %w1, %0" : "=a"(value) : "d"(port) : "memory");
    return value;
}
#else
#define PortWrite __outdword
#define PortRead __indword
#endif

static void RegWrite(PDEV d, ULONG index, ULONG value)
{
    PortWrite((USHORT)(d->io + DGPU_PORT_INDEX), index);
    PortWrite((USHORT)(d->io + DGPU_PORT_VALUE), value);
}

static ULONG RegRead(PDEV d, ULONG index)
{
    PortWrite((USHORT)(d->io + DGPU_PORT_INDEX), index);
    return PortRead((USHORT)(d->io + DGPU_PORT_VALUE));
}

/* метка отладки: старший байт — функция, младшие — подробности */
static void DTrace(PDEV d, ULONG code)
{
    if (d && d->io)
    {
        RegWrite(d, DGPU_REG_DEBUG, code);
    }
}

static volatile ULONG* Ring(PDEV d)
{
    return (volatile ULONG*)(d->fb + d->vramSize - DGPU_RING_SIZE);
}

static void RingFlush(PDEV d)
{
    if (d->pending)
    {
        /* карта выполняет всё до хвоста прямо во время записи порта */
        PortWrite((USHORT)(d->io + DGPU_PORT_DOORBELL), d->tail);
        d->pending = 0;
    }
}

static void RingPut(PDEV d, ULONG value)
{
    Ring(d)[d->tail / 4] = value;
    d->tail = (d->tail + 4) & (DGPU_RING_SIZE - 1);
    d->pending += 4;
}

static void RingReserve(PDEV d, ULONG words)
{
    if (d->pending + words * 4 + 64 > DGPU_RING_SIZE)
    {
        RingFlush(d);
    }
}


/* ---- режимы ---- */

static void AddMode(PDEV d, ULONG w, ULONG h)
{
    ULONG i;

    w &= ~7UL;

    if (d->modeCount >= MAX_MODES || w < 640 || h < 400 || w > d->maxWidth || h > d->maxHeight ||
        (ULONGLONG)w * 4 * h > d->vramSize - DGPU_RING_SIZE)
    {
        return;
    }

    for (i = 0; i < d->modeCount; i++)
    {
        if (d->modes[i].width == w && d->modes[i].height == h)
        {
            return;
        }
    }

    d->modes[d->modeCount].width = w;
    d->modes[d->modeCount].height = h;
    d->modeCount++;
}

static void BuildModes(PDEV d)
{
    static const USHORT sizes[][2] =
    {
        { 1024, 768 }, { 640, 480 }, { 800, 600 }, { 1152, 864 }, { 1280, 720 }, { 1280, 768 }, { 1280, 800 },
        { 1280, 960 }, { 1280, 1024 }, { 1360, 768 }, { 1366, 768 }, { 1440, 900 }, { 1600, 900 }, { 1600, 1200 },
        { 1680, 1050 }, { 1920, 1080 }, { 1920, 1200 }, { 2048, 1152 }, { 2560, 1440 }, { 2560, 1600 }, { 3392, 2400 }, { 3840, 2160 }
    };
    ULONG i;

    d->modeCount = 0;

    /* первым — размер окна хоста (телефона): он «предпочтительный» */
    d->hostWidth = RegRead(d, DGPU_REG_HOST_WIDTH);
    d->hostHeight = RegRead(d, DGPU_REG_HOST_HEIGHT);
    AddMode(d, d->hostWidth, d->hostHeight);

    for (i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++)
    {
        AddMode(d, sizes[i][0], sizes[i][1]);
    }

    /* режим, с которым загрузилась Windows (VESA) — тоже, иначе картинка мигнёт */
    if (d->havePost)
    {
        AddMode(d, d->post.Width, d->post.Height);
    }

    /* текущий режим не должен пропасть из списка */
    if (d->width && d->height)
    {
        AddMode(d, d->width, d->height);
    }
}

/* окно эмулятора потянули (или повернули телефон): пересобрать список, чтобы в нём был ровно этот размер —
   тогда DimoboxTools в госте переключит Windows точно под окно */
static void RefreshModes(PDEV d)
{
    if (d->fb && (RegRead(d, DGPU_REG_HOST_WIDTH) != d->hostWidth || RegRead(d, DGPU_REG_HOST_HEIGHT) != d->hostHeight))
    {
        BuildModes(d);
    }
}

static BOOLEAN HasMode(PDEV d, ULONG w, ULONG h)
{
    ULONG i;

    for (i = 0; i < d->modeCount; i++)
    {
        if (d->modes[i].width == w && d->modes[i].height == h)
        {
            return TRUE;
        }
    }

    return FALSE;
}

static void SetMode(PDEV d, ULONG w, ULONG h, ULONG pitch, ULONG offset)
{
    KIRQL irql;

    KeAcquireSpinLock(&d->lock, &irql);
    RegWrite(d, DGPU_REG_WIDTH, w);
    RegWrite(d, DGPU_REG_HEIGHT, h);
    RegWrite(d, DGPU_REG_BPP, 32);
    RegWrite(d, DGPU_REG_PITCH, pitch);
    RegWrite(d, DGPU_REG_FB_OFFSET, offset);
    RegWrite(d, DGPU_REG_RING_LO, d->frame.LowPart + d->vramSize - DGPU_RING_SIZE);
    RegWrite(d, DGPU_REG_RING_HI, (ULONG)d->frame.HighPart);
    RegWrite(d, DGPU_REG_RING_SIZE, DGPU_RING_SIZE);
    RegWrite(d, DGPU_REG_ENABLE, 1);
    d->tail = 0;
    d->pending = 0;
    d->width = w;
    d->height = h;
    d->pitch = pitch;
    d->offset = offset;
    KeReleaseSpinLock(&d->lock, irql);
}


/* ---- устройство ---- */

static NTSTATUS AddDevice(PDEVICE_OBJECT pdo, PVOID* context)
{
    PDEV d = (PDEV)ExAllocatePoolWithTag(NonPagedPoolNx, sizeof(DEV), TAG);

    if (!d)
    {
        return STATUS_NO_MEMORY;
    }

    RtlZeroMemory(d, sizeof(DEV));
    d->pdo = pdo;
    KeInitializeSpinLock(&d->lock);
    *context = d;

    return STATUS_SUCCESS;
}

static NTSTATUS RemoveDevice(PVOID context)
{
    ExFreePoolWithTag(context, TAG);
    return STATUS_SUCCESS;
}

static NTSTATUS StartDevice(PVOID context, PDXGK_START_INFO startInfo, PDXGKRNL_INTERFACE dx, PULONG sources, PULONG children)
{
    PDEV d = (PDEV)context;
    DXGK_DEVICE_INFO info;
    PCM_RESOURCE_LIST list;
    ULONG i, j;
    BOOLEAN haveFrame = FALSE, haveIo = FALSE;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(startInfo);
    RtlCopyMemory(&d->dx, dx, sizeof(DXGKRNL_INTERFACE));

    status = d->dx.DxgkCbGetDeviceInformation(d->dx.DeviceHandle, &info);

    if (!NT_SUCCESS(status))
    {
        return status;
    }

    list = info.TranslatedResourceList;

    for (i = 0; list && i < list->Count; i++)
    {
        PCM_PARTIAL_RESOURCE_LIST partial = &list->List[i].PartialResourceList;

        for (j = 0; j < partial->Count; j++)
        {
            PCM_PARTIAL_RESOURCE_DESCRIPTOR r = &partial->PartialDescriptors[j];

            if (r->Type == CmResourceTypeMemory && !haveFrame)
            {
                d->frame = r->u.Memory.Start;
                d->vramSize = r->u.Memory.Length;
                haveFrame = TRUE;
            }
            else if (r->Type == CmResourceTypePort && !haveIo)
            {
                d->io = r->u.Port.Start.LowPart;
                haveIo = TRUE;
            }
        }
    }

    if (!haveFrame || !haveIo || RegRead(d, DGPU_REG_ID) != DGPU_MAGIC)
    {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    i = RegRead(d, DGPU_REG_VRAM_SIZE);

    if (i && i < d->vramSize)
    {
        d->vramSize = i;
    }

    d->maxWidth = RegRead(d, DGPU_REG_MAX_WIDTH);
    d->maxHeight = RegRead(d, DGPU_REG_MAX_HEIGHT);
    d->fb = (PUCHAR)MmMapIoSpace(d->frame, d->vramSize, MmWriteCombined);

    if (!d->fb)
    {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    /* картинка загрузки (VESA): продолжаем показывать её же, пока Windows не выберет режим */
    RtlZeroMemory(&d->post, sizeof(d->post));
    d->havePost = NT_SUCCESS(d->dx.DxgkCbAcquirePostDisplayOwnership(d->dx.DeviceHandle, &d->post)) &&
        d->post.Width >= 640 && d->post.Height >= 400 && d->post.PhysicAddress.QuadPart >= d->frame.QuadPart &&
        d->post.PhysicAddress.QuadPart + (LONGLONG)d->post.Pitch * d->post.Height <= d->frame.QuadPart + d->vramSize - DGPU_RING_SIZE;

    BuildModes(d);

    if (d->modeCount == 0)
    {
        MmUnmapIoSpace(d->fb, d->vramSize);
        d->fb = NULL;
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    if (d->havePost)
    {
        SetMode(d, d->post.Width, d->post.Height, d->post.Pitch, (ULONG)(d->post.PhysicAddress.QuadPart - d->frame.QuadPart));
    }
    else
    {
        RtlZeroMemory(d->fb, d->modes[0].width * 4 * d->modes[0].height);
        SetMode(d, d->modes[0].width, d->modes[0].height, d->modes[0].width * 4, 0);
    }

    *sources = 1;
    *children = 1;
    d->started = TRUE;
    RegWrite(d, DGPU_REG_IRQ_MASK, DGPU_IRQ_HOST_SIZE);
    DTrace(d, 0x10000000 | (d->havePost ? 0x100000 : 0) | d->modeCount);

    return STATUS_SUCCESS;
}

static NTSTATUS StopDevice(PVOID context)
{
    PDEV d = (PDEV)context;

    if (d->fb)
    {
        RegWrite(d, DGPU_REG_IRQ_MASK, 0);
        RegWrite(d, DGPU_REG_CURSOR_ON, 0);
        MmUnmapIoSpace(d->fb, d->vramSize);
        d->fb = NULL;
    }

    d->started = FALSE;

    return STATUS_SUCCESS;
}

static NTSTATUS StopDeviceAndReleasePostDisplayOwnership(PVOID context, D3DDDI_VIDEO_PRESENT_TARGET_ID target,
    PDXGK_DISPLAY_INFORMATION displayInfo)
{
    PDEV d = (PDEV)context;

    UNREFERENCED_PARAMETER(target);

    /* кадр остаётся на экране: его подхватит стандартный драйвер Microsoft */
    displayInfo->Width = d->width;
    displayInfo->Height = d->height;
    displayInfo->Pitch = d->pitch;
    displayInfo->ColorFormat = D3DDDIFMT_X8R8G8B8;
    displayInfo->PhysicAddress.QuadPart = d->frame.QuadPart + d->offset;
    displayInfo->TargetId = 0;
    displayInfo->AcpiId = 0;

    return StopDevice(context);
}

static NTSTATUS DispatchIoRequest(PVOID context, ULONG source, PVIDEO_REQUEST_PACKET packet)
{
    UNREFERENCED_PARAMETER(context);
    UNREFERENCED_PARAMETER(source);
    UNREFERENCED_PARAMETER(packet);
    return STATUS_NOT_SUPPORTED;
}

static BOOLEAN InterruptRoutine(PVOID context, ULONG message)
{
    PDEV d = (PDEV)context;
    ULONG status;

    UNREFERENCED_PARAMETER(message);

    if (!d->io || !d->started)
    {
        return FALSE;
    }

    /* отдельный порт состояния: не трогает пару «индекс/значение», которую может держать другой поток */
    status = PortRead((USHORT)(d->io + DGPU_PORT_IRQ));

    if (!status)
    {
        return FALSE;
    }

    PortWrite((USHORT)(d->io + DGPU_PORT_IRQ), status);

    if (status & DGPU_IRQ_HOST_SIZE)
    {
        InterlockedExchange(&d->hostChanged, 1);
        d->dx.DxgkCbQueueDpc(d->dx.DeviceHandle);
    }

    return TRUE;
}

static VOID DpcRoutine(PVOID context)
{
    PDEV d = (PDEV)context;

    d->dx.DxgkCbNotifyDpc(d->dx.DeviceHandle);

    /* окно потянули: «переподключить монитор» — Windows заново спросит режимы (RecommendMonitorModes,
       EnumVidPnCofuncModality) и увидит размер окна; DimoboxTools в госте затем переключит разрешение */
    if (InterlockedExchange(&d->hostChanged, 0) && d->started)
    {
        DXGK_CHILD_STATUS status;

        RtlZeroMemory(&status, sizeof(status));
        status.Type = StatusConnection;
        status.ChildUid = 0;
        status.HotPlug.Connected = FALSE;
        d->dx.DxgkCbIndicateChildStatus(d->dx.DeviceHandle, &status);
        status.HotPlug.Connected = TRUE;
        d->dx.DxgkCbIndicateChildStatus(d->dx.DeviceHandle, &status);
    }
}

static NTSTATUS QueryChildRelations(PVOID context, PDXGK_CHILD_DESCRIPTOR children, ULONG size)
{
    UNREFERENCED_PARAMETER(context);

    if (size < 2 * sizeof(DXGK_CHILD_DESCRIPTOR))
    {
        return STATUS_BUFFER_TOO_SMALL;
    }

    DTrace((PDEV)context, 0x90000000);
    children[0].ChildDeviceType = TypeVideoOutput;
    children[0].ChildCapabilities.HpdAwareness = HpdAwarenessAlwaysConnected;
    children[0].ChildCapabilities.Type.VideoOutput.InterfaceTechnology = D3DKMDT_VOT_OTHER;
    children[0].ChildCapabilities.Type.VideoOutput.MonitorOrientationAwareness = D3DKMDT_MOA_NONE;
    children[0].ChildCapabilities.Type.VideoOutput.SupportsSdtvModes = FALSE;
    children[0].AcpiUid = 0;
    children[0].ChildUid = 0;

    return STATUS_SUCCESS;
}

static NTSTATUS QueryChildStatus(PVOID context, PDXGK_CHILD_STATUS status, BOOLEAN nonDestructive)
{
    UNREFERENCED_PARAMETER(context);
    UNREFERENCED_PARAMETER(nonDestructive);

    DTrace((PDEV)context, 0xA0000000 | status->Type);

    switch (status->Type)
    {
    case StatusConnection:
        status->HotPlug.Connected = TRUE;
        return STATUS_SUCCESS;

    case StatusRotation:
        status->Rotation.Angle = 0;
        return STATUS_SUCCESS;

    default:
        return STATUS_NOT_SUPPORTED;
    }
}

static NTSTATUS QueryDeviceDescriptor(PVOID context, ULONG child, PDXGK_DEVICE_DESCRIPTOR descriptor)
{
    UNREFERENCED_PARAMETER(context);
    UNREFERENCED_PARAMETER(child);
    UNREFERENCED_PARAMETER(descriptor);

    /* EDID нет: режимы монитора даёт RecommendMonitorModes */
    return STATUS_MONITOR_NO_DESCRIPTOR;
}

static NTSTATUS SetPowerState(PVOID context, ULONG uid, DEVICE_POWER_STATE state, POWER_ACTION action)
{
    UNREFERENCED_PARAMETER(context);
    UNREFERENCED_PARAMETER(uid);
    UNREFERENCED_PARAMETER(state);
    UNREFERENCED_PARAMETER(action);
    return STATUS_SUCCESS;
}

static VOID ResetDevice(PVOID context)
{
    UNREFERENCED_PARAMETER(context);
}

static VOID Unload(VOID)
{
}

static NTSTATUS APIENTRY QueryAdapterInfo(CONST HANDLE adapter, CONST DXGKARG_QUERYADAPTERINFO* q)
{
    DXGK_DRIVERCAPS* caps;

    if (q->Type != DXGKQAITYPE_DRIVERCAPS)
    {
        DTrace((PDEV)adapter, 0x21000000 | q->Type);
        return STATUS_NOT_SUPPORTED;
    }

    if (q->OutputDataSize < (UINT)FIELD_OFFSET(DXGK_DRIVERCAPS, SupportPerEngineTDR))
    {
        return STATUS_BUFFER_TOO_SMALL;
    }

    DTrace((PDEV)adapter, 0x20000000 | q->OutputDataSize);
    caps = (DXGK_DRIVERCAPS*)q->pOutputData;
    RtlZeroMemory(caps, q->OutputDataSize);
    caps->HighestAcceptableAddress.QuadPart = -1;
    caps->MaxPointerWidth = CURSOR_MAX;
    caps->MaxPointerHeight = CURSOR_MAX;
    caps->PointerCaps.Monochrome = 1;
    caps->PointerCaps.Color = 1;
    caps->WDDMVersion = DXGKDDI_WDDMv1_2;
    caps->SupportNonVGA = TRUE;
    caps->SupportSmoothRotation = FALSE;

    return STATUS_SUCCESS;
}


/* ---- курсор ---- */

static void CursorMove(PDEV d, LONG x, LONG y, BOOLEAN visible)
{
    KIRQL irql;

    if (!d->fb)
    {
        return;
    }

    KeAcquireSpinLock(&d->lock, &irql);
    RingReserve(d, 4);
    RingPut(d, DGPU_CMD(DGPU_CMD_CURSOR_MOVE, 4));
    RingPut(d, (ULONG)(x < 0 ? 0 : x));
    RingPut(d, (ULONG)(y < 0 ? 0 : y));
    RingPut(d, visible ? 1 : 0);
    RingFlush(d);
    KeReleaseSpinLock(&d->lock, irql);
}

static NTSTATUS APIENTRY SetPointerPosition(CONST HANDLE adapter, CONST DXGKARG_SETPOINTERPOSITION* p)
{
    /* X, Y — левый верхний угол картинки курсора (точка «горячая» уже учтена) */
    CursorMove((PDEV)adapter, p->X, p->Y, p->Flags.Visible ? TRUE : FALSE);
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY SetPointerShape(CONST HANDLE adapter, CONST DXGKARG_SETPOINTERSHAPE* p)
{
    PDEV d = (PDEV)adapter;
    ULONG w = p->Width, h = p->Height, i, j, n;
    KIRQL irql;
    const UCHAR* pixels = (const UCHAR*)p->pPixels;

    if (!d->fb || w == 0 || h == 0 || w > CURSOR_MAX || h > CURSOR_MAX)
    {
        return STATUS_INVALID_PARAMETER;
    }

    for (j = 0; j < h; j++)
    {
        for (i = 0; i < w; i++)
        {
            ULONG c;

            if (p->Flags.Color)
            {
                /* 32 бита BGRA, альфа не умножена */
                c = ((const ULONG*)(pixels + j * p->Pitch))[i];
            }
            else if (p->Flags.Monochrome)
            {
                /* AND-маска (h строк), за ней XOR-маска (h строк) */
                ULONG a = (pixels[j * p->Pitch + i / 8] >> (7 - (i & 7))) & 1;
                ULONG x = (pixels[(j + h) * p->Pitch + i / 8] >> (7 - (i & 7))) & 1;

                c = a && !x ? 0 : (!a && x ? 0xFFFFFFFF : 0xFF000000);
            }
            else
            {
                return STATUS_INVALID_PARAMETER;
            }

            d->cursor[j * w + i] = c;
        }
    }

    n = 5 + w * h;
    KeAcquireSpinLock(&d->lock, &irql);
    RingFlush(d);
    RingReserve(d, n);
    RingPut(d, DGPU_CMD(DGPU_CMD_CURSOR_DEFINE, n));
    RingPut(d, w);
    RingPut(d, h);
    RingPut(d, 0);
    RingPut(d, 0);

    for (i = 0; i < w * h; i++)
    {
        RingPut(d, d->cursor[i]);
    }

    RingFlush(d);
    KeReleaseSpinLock(&d->lock, irql);

    return STATUS_SUCCESS;
}


/* ---- вывод кадра ---- */

static NTSTATUS APIENTRY PresentDisplayOnly(CONST HANDLE adapter, CONST DXGKARG_PRESENT_DISPLAYONLY* p)
{
    PDEV d = (PDEV)adapter;
    ULONG i;
    LONG y;
    KIRQL irql;

    if (d->presents++ < 4)
    {
        DTrace(d, 0x70000000 | (p->BytesPerPixel << 16) | (p->NumMoves << 8) | p->NumDirtyRects);
    }

    if (!d->fb || p->BytesPerPixel != 4 || p->VidPnSourceId != 0)
    {
        return STATUS_SUCCESS;
    }

    /* перемещения (окно потащили, прокрутка) — копия внутри видеопамяти на хосте */
    if (p->NumMoves)
    {
        KeAcquireSpinLock(&d->lock, &irql);

        for (i = 0; i < p->NumMoves; i++)
        {
            const D3DKMT_MOVE_RECT* m = &p->pMoves[i];
            LONG w = m->DestRect.right - m->DestRect.left, h = m->DestRect.bottom - m->DestRect.top;

            if (w <= 0 || h <= 0 || m->DestRect.left < 0 || m->DestRect.top < 0 || m->SourcePoint.x < 0 || m->SourcePoint.y < 0 ||
                (ULONG)m->DestRect.right > d->width || (ULONG)m->DestRect.bottom > d->height ||
                (ULONG)(m->SourcePoint.x + w) > d->width || (ULONG)(m->SourcePoint.y + h) > d->height)
            {
                continue;
            }

            RingReserve(d, 7);
            RingPut(d, DGPU_CMD(DGPU_CMD_COPY, 7));
            RingPut(d, (ULONG)m->SourcePoint.x);
            RingPut(d, (ULONG)m->SourcePoint.y);
            RingPut(d, (ULONG)m->DestRect.left);
            RingPut(d, (ULONG)m->DestRect.top);
            RingPut(d, (ULONG)w);
            RingPut(d, (ULONG)h);
        }

        RingFlush(d);
        KeReleaseSpinLock(&d->lock, irql);
    }

    /* изменённые прямоугольники — из системной памяти в кадр */
    for (i = 0; i < p->NumDirtyRects; i++)
    {
        RECT r = p->pDirtyRect[i];

        if (r.left < 0) r.left = 0;
        if (r.top < 0) r.top = 0;
        if ((ULONG)r.right > d->width) r.right = (LONG)d->width;
        if ((ULONG)r.bottom > d->height) r.bottom = (LONG)d->height;

        if (r.right <= r.left || r.bottom <= r.top)
        {
            continue;
        }

        for (y = r.top; y < r.bottom; y++)
        {
            RtlCopyMemory(d->fb + d->offset + (SIZE_T)y * d->pitch + (SIZE_T)r.left * 4,
                (const UCHAR*)p->pSource + (SIZE_T)y * p->Pitch + (SIZE_T)r.left * 4, (SIZE_T)(r.right - r.left) * 4);
        }
    }

    return STATUS_SUCCESS;
}


/* ---- VidPN: режимы источника, цели и монитора ---- */

static void FillSignal(D3DKMDT_VIDEO_SIGNAL_INFO* s, ULONG w, ULONG h)
{
    s->VideoStandard = D3DKMDT_VSS_OTHER;
    s->TotalSize.cx = w;
    s->TotalSize.cy = h;
    s->ActiveSize.cx = w;
    s->ActiveSize.cy = h;
    /* частоты «не указаны» (как у стандартного драйвера и virtio-gpu): иначе Windows отбрасывает режимы */
    s->VSyncFreq.Numerator = D3DKMDT_FREQUENCY_NOTSPECIFIED;
    s->VSyncFreq.Denominator = D3DKMDT_FREQUENCY_NOTSPECIFIED;
    s->HSyncFreq.Numerator = D3DKMDT_FREQUENCY_NOTSPECIFIED;
    s->HSyncFreq.Denominator = D3DKMDT_FREQUENCY_NOTSPECIFIED;
    s->PixelRate = D3DKMDT_FREQUENCY_NOTSPECIFIED;
    s->ScanLineOrdering = D3DDDI_VSSLO_PROGRESSIVE;
}

static NTSTATUS AddSourceModes(PDEV d, D3DKMDT_HVIDPN vidpn, CONST DXGK_VIDPN_INTERFACE* vi, D3DDDI_VIDEO_PRESENT_SOURCE_ID source,
    ULONG onlyW, ULONG onlyH)
{
    D3DKMDT_HVIDPNSOURCEMODESET set;
    CONST DXGK_VIDPNSOURCEMODESET_INTERFACE* si;
    NTSTATUS status = vi->pfnCreateNewSourceModeSet(vidpn, source, &set, &si);
    ULONG i;

    if (!NT_SUCCESS(status))
    {
        return status;
    }

    for (i = 0; i < d->modeCount; i++)
    {
        D3DKMDT_VIDPN_SOURCE_MODE* m;

        if (onlyW && (d->modes[i].width != onlyW || d->modes[i].height != onlyH))
        {
            continue;
        }

        if (!NT_SUCCESS(si->pfnCreateNewModeInfo(set, &m)))
        {
            continue;
        }

        m->Type = D3DKMDT_RMT_GRAPHICS;
        m->Format.Graphics.PrimSurfSize.cx = d->modes[i].width;
        m->Format.Graphics.PrimSurfSize.cy = d->modes[i].height;
        m->Format.Graphics.VisibleRegionSize = m->Format.Graphics.PrimSurfSize;
        m->Format.Graphics.Stride = d->modes[i].width * 4;
        m->Format.Graphics.PixelFormat = D3DDDIFMT_A8R8G8B8;
        m->Format.Graphics.ColorBasis = D3DKMDT_CB_SCRGB;
        m->Format.Graphics.PixelValueAccessMode = D3DKMDT_PVAM_DIRECT;

        if (!NT_SUCCESS(si->pfnAddMode(set, m)))
        {
            si->pfnReleaseModeInfo(set, m);
        }
    }

    status = vi->pfnAssignSourceModeSet(vidpn, source, set);

    if (!NT_SUCCESS(status))
    {
        vi->pfnReleaseSourceModeSet(vidpn, set);
    }

    return status;
}

static NTSTATUS AddTargetModes(PDEV d, D3DKMDT_HVIDPN vidpn, CONST DXGK_VIDPN_INTERFACE* vi, D3DDDI_VIDEO_PRESENT_TARGET_ID target,
    ULONG onlyW, ULONG onlyH)
{
    D3DKMDT_HVIDPNTARGETMODESET set;
    CONST DXGK_VIDPNTARGETMODESET_INTERFACE* ti;
    NTSTATUS status = vi->pfnCreateNewTargetModeSet(vidpn, target, &set, &ti);
    ULONG i;

    if (!NT_SUCCESS(status))
    {
        return status;
    }

    for (i = 0; i < d->modeCount; i++)
    {
        D3DKMDT_VIDPN_TARGET_MODE* m;

        if (onlyW && (d->modes[i].width != onlyW || d->modes[i].height != onlyH))
        {
            continue;
        }

        if (!NT_SUCCESS(ti->pfnCreateNewModeInfo(set, &m)))
        {
            continue;
        }

        FillSignal(&m->VideoSignalInfo, d->modes[i].width, d->modes[i].height);
        m->Preference = i == 0 ? D3DKMDT_MP_PREFERRED : D3DKMDT_MP_NOTPREFERRED;
        status = ti->pfnAddMode(set, m);

        if (!NT_SUCCESS(status))
        {
            DTrace(d, 0x55000000 | (status & 0xFFFFFF));
            ti->pfnReleaseModeInfo(set, m);
        }
    }

    status = vi->pfnAssignTargetModeSet(vidpn, target, set);

    if (!NT_SUCCESS(status))
    {
        vi->pfnReleaseTargetModeSet(vidpn, set);
    }

    return status;
}

/* размер закреплённого режима источника (0 — не закреплён) */
static void PinnedSource(D3DKMDT_HVIDPN vidpn, CONST DXGK_VIDPN_INTERFACE* vi, D3DDDI_VIDEO_PRESENT_SOURCE_ID source, ULONG* w, ULONG* h)
{
    D3DKMDT_HVIDPNSOURCEMODESET set;
    CONST DXGK_VIDPNSOURCEMODESET_INTERFACE* si;
    CONST D3DKMDT_VIDPN_SOURCE_MODE* m = NULL;

    *w = 0;
    *h = 0;

    if (!NT_SUCCESS(vi->pfnAcquireSourceModeSet(vidpn, source, &set, &si)))
    {
        return;
    }

    if (NT_SUCCESS(si->pfnAcquirePinnedModeInfo(set, &m)) && m)
    {
        *w = m->Format.Graphics.PrimSurfSize.cx;
        *h = m->Format.Graphics.PrimSurfSize.cy;
        si->pfnReleaseModeInfo(set, m);
    }

    vi->pfnReleaseSourceModeSet(vidpn, set);
}

static void PinnedTarget(D3DKMDT_HVIDPN vidpn, CONST DXGK_VIDPN_INTERFACE* vi, D3DDDI_VIDEO_PRESENT_TARGET_ID target, ULONG* w, ULONG* h)
{
    D3DKMDT_HVIDPNTARGETMODESET set;
    CONST DXGK_VIDPNTARGETMODESET_INTERFACE* ti;
    CONST D3DKMDT_VIDPN_TARGET_MODE* m = NULL;

    *w = 0;
    *h = 0;

    if (!NT_SUCCESS(vi->pfnAcquireTargetModeSet(vidpn, target, &set, &ti)))
    {
        return;
    }

    if (NT_SUCCESS(ti->pfnAcquirePinnedModeInfo(set, &m)) && m)
    {
        *w = m->VideoSignalInfo.ActiveSize.cx;
        *h = m->VideoSignalInfo.ActiveSize.cy;
        ti->pfnReleaseModeInfo(set, m);
    }

    vi->pfnReleaseTargetModeSet(vidpn, set);
}

static NTSTATUS APIENTRY IsSupportedVidPn(CONST HANDLE adapter, DXGKARG_ISSUPPORTEDVIDPN* p)
{
    PDEV d = (PDEV)adapter;
    CONST DXGK_VIDPN_INTERFACE* vi;
    D3DKMDT_HVIDPNTOPOLOGY topology;
    CONST DXGK_VIDPNTOPOLOGY_INTERFACE* tpi;
    SIZE_T paths = 0;
    ULONG w, h;
    NTSTATUS status;

    p->IsVidPnSupported = FALSE;

    if (!p->hDesiredVidPn)
    {
        p->IsVidPnSupported = TRUE;
        return STATUS_SUCCESS;
    }

    status = d->dx.DxgkCbQueryVidPnInterface(p->hDesiredVidPn, DXGK_VIDPN_INTERFACE_VERSION_V1, &vi);

    if (!NT_SUCCESS(status))
    {
        return status;
    }

    status = vi->pfnGetTopology(p->hDesiredVidPn, &topology, &tpi);

    if (!NT_SUCCESS(status))
    {
        return status;
    }

    tpi->pfnGetNumPaths(topology, &paths);

    if (paths > 1)
    {
        return STATUS_SUCCESS;
    }

    RefreshModes(d);
    PinnedSource(p->hDesiredVidPn, vi, 0, &w, &h);
    p->IsVidPnSupported = w == 0 || HasMode(d, w, h);
    DTrace(d, 0x30000000 | (p->IsVidPnSupported ? 0x800000 : 0) | (w << 11) | h);

    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY RecommendFunctionalVidPn(CONST HANDLE adapter, CONST DXGKARG_RECOMMENDFUNCTIONALVIDPN* CONST p)
{
    DTrace((PDEV)adapter, 0x40000000);
    UNREFERENCED_PARAMETER(p);
    return STATUS_GRAPHICS_NO_RECOMMENDED_FUNCTIONAL_VIDPN;
}

static NTSTATUS APIENTRY EnumVidPnCofuncModality(CONST HANDLE adapter, CONST DXGKARG_ENUMVIDPNCOFUNCMODALITY* CONST p)
{
    PDEV d = (PDEV)adapter;
    CONST DXGK_VIDPN_INTERFACE* vi;
    D3DKMDT_HVIDPNTOPOLOGY topology;
    CONST DXGK_VIDPNTOPOLOGY_INTERFACE* tpi;
    CONST D3DKMDT_VIDPN_PRESENT_PATH* path = NULL;
    NTSTATUS status;

    RefreshModes(d);
    DTrace(d, 0x50000000 | p->EnumPivotType);
    status = d->dx.DxgkCbQueryVidPnInterface(p->hConstrainingVidPn, DXGK_VIDPN_INTERFACE_VERSION_V1, &vi);

    if (!NT_SUCCESS(status))
    {
        return status;
    }

    status = vi->pfnGetTopology(p->hConstrainingVidPn, &topology, &tpi);

    if (!NT_SUCCESS(status))
    {
        return status;
    }

    status = tpi->pfnAcquireFirstPathInfo(topology, &path);

    if (status == STATUS_GRAPHICS_DATASET_IS_EMPTY)
    {
        return STATUS_SUCCESS;
    }

    while (NT_SUCCESS(status) && path)
    {
        CONST D3DKMDT_VIDPN_PRESENT_PATH* next = NULL;
        ULONG sw, sh, tw, th;
        BOOLEAN pivotSource = p->EnumPivotType == D3DKMDT_EPT_VIDPNSOURCE && p->EnumPivot.VidPnSourceId == path->VidPnSourceId;
        BOOLEAN pivotTarget = p->EnumPivotType == D3DKMDT_EPT_VIDPNTARGET && p->EnumPivot.VidPnTargetId == path->VidPnTargetId;

        PinnedSource(p->hConstrainingVidPn, vi, path->VidPnSourceId, &sw, &sh);
        PinnedTarget(p->hConstrainingVidPn, vi, path->VidPnTargetId, &tw, &th);

        /* источник не закреплён — все режимы (цель потом подстроится под выбранный: смена разрешения так и работает) */
        DTrace(d, 0x52000000 | (sw ? 1 : 0) | (tw ? 2 : 0) | (pivotSource ? 4 : 0) | (pivotTarget ? 8 : 0));

        if (!pivotSource && sw == 0)
        {
            DTrace(d, 0x54000000 | (AddSourceModes(d, p->hConstrainingVidPn, vi, path->VidPnSourceId, 0, 0) & 0xFFFFFF));
        }

        if (!pivotTarget && tw == 0)
        {
            DTrace(d, 0x53000000 | (AddTargetModes(d, p->hConstrainingVidPn, vi, path->VidPnTargetId, sw, sh) & 0xFFFFFF));
        }

        /* поворот и растяжение: только «как есть» */
        if (path->ContentTransformation.Scaling == D3DKMDT_VPPS_UNPINNED ||
            path->ContentTransformation.Rotation == D3DKMDT_VPPR_UNPINNED)
        {
            D3DKMDT_VIDPN_PRESENT_PATH update = *path;

            if (update.ContentTransformation.Scaling == D3DKMDT_VPPS_UNPINNED)
            {
                RtlZeroMemory(&update.ContentTransformation.ScalingSupport, sizeof(update.ContentTransformation.ScalingSupport));
                update.ContentTransformation.ScalingSupport.Identity = 1;
            }

            if (update.ContentTransformation.Rotation == D3DKMDT_VPPR_UNPINNED)
            {
                RtlZeroMemory(&update.ContentTransformation.RotationSupport, sizeof(update.ContentTransformation.RotationSupport));
                update.ContentTransformation.RotationSupport.Identity = 1;
            }

            tpi->pfnUpdatePathSupportInfo(topology, &update);
        }

        status = tpi->pfnAcquireNextPathInfo(topology, path, &next);
        tpi->pfnReleasePathInfo(topology, path);
        path = next;
    }

    DTrace(d, 0x51000000 | (status & 0xFFFFFF));
    return status == STATUS_GRAPHICS_NO_MORE_ELEMENTS_IN_DATASET ? STATUS_SUCCESS : status;
}

static NTSTATUS APIENTRY SetVidPnSourceVisibility(CONST HANDLE adapter, CONST DXGKARG_SETVIDPNSOURCEVISIBILITY* p)
{
    DTrace((PDEV)adapter, 0xD0000000 | p->Visible);
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY CommitVidPn(CONST HANDLE adapter, CONST DXGKARG_COMMITVIDPN* CONST p)
{
    PDEV d = (PDEV)adapter;
    CONST DXGK_VIDPN_INTERFACE* vi;
    ULONG w, h;
    NTSTATUS status;

    DTrace(d, 0x61000000);
    status = d->dx.DxgkCbQueryVidPnInterface(p->hFunctionalVidPn, DXGK_VIDPN_INTERFACE_VERSION_V1, &vi);

    if (!NT_SUCCESS(status))
    {
        return status;
    }

    PinnedSource(p->hFunctionalVidPn, vi, 0, &w, &h);
    DTrace(d, 0x60000000 | (w << 12) | h);

    if (w && h && d->fb)
    {
        if (!HasMode(d, w, h))
        {
            return STATUS_GRAPHICS_INVALID_VIDPN_SOURCEMODESET;
        }

        if (w != d->width || h != d->height || d->offset != 0 || d->pitch != w * 4)
        {
            RtlZeroMemory(d->fb, (SIZE_T)w * 4 * h);
            SetMode(d, w, h, w * 4, 0);
        }
    }

    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY UpdateActiveVidPnPresentPath(CONST HANDLE adapter, CONST DXGKARG_UPDATEACTIVEVIDPNPRESENTPATH* CONST p)
{
    UNREFERENCED_PARAMETER(adapter);
    UNREFERENCED_PARAMETER(p);
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY RecommendMonitorModes(CONST HANDLE adapter, CONST DXGKARG_RECOMMENDMONITORMODES* CONST p)
{
    PDEV d = (PDEV)adapter;
    ULONG i;

    RefreshModes(d);
    DTrace(d, 0x80000000 | d->modeCount);

    for (i = 0; i < d->modeCount; i++)
    {
        D3DKMDT_MONITOR_SOURCE_MODE* m;

        if (!NT_SUCCESS(p->pMonitorSourceModeSetInterface->pfnCreateNewModeInfo(p->hMonitorSourceModeSet, &m)))
        {
            continue;
        }

        FillSignal(&m->VideoSignalInfo, d->modes[i].width, d->modes[i].height);
        m->ColorBasis = D3DKMDT_CB_SRGB;
        m->ColorCoeffDynamicRanges.FirstChannel = 8;
        m->ColorCoeffDynamicRanges.SecondChannel = 8;
        m->ColorCoeffDynamicRanges.ThirdChannel = 8;
        m->ColorCoeffDynamicRanges.FourthChannel = 0;
        m->Origin = D3DKMDT_MCO_DRIVER;
        m->Preference = i == 0 ? D3DKMDT_MP_PREFERRED : D3DKMDT_MP_NOTPREFERRED;

        if (!NT_SUCCESS(p->pMonitorSourceModeSetInterface->pfnAddMode(p->hMonitorSourceModeSet, m)))
        {
            p->pMonitorSourceModeSetInterface->pfnReleaseModeInfo(p->hMonitorSourceModeSet, m);
        }
    }

    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY QueryVidPnHWCapability(CONST HANDLE adapter, DXGKARG_QUERYVIDPNHWCAPABILITY* p)
{
    UNREFERENCED_PARAMETER(adapter);
    RtlZeroMemory(&p->VidPnHWCaps, sizeof(p->VidPnHWCaps));
    return STATUS_SUCCESS;
}


/* ---- синий экран и загрузка ---- */

static NTSTATUS SystemDisplayEnable(PVOID context, D3DDDI_VIDEO_PRESENT_TARGET_ID target, PDXGKARG_SYSTEM_DISPLAY_ENABLE_FLAGS flags,
    UINT* width, UINT* height, D3DDDIFORMAT* format)
{
    PDEV d = (PDEV)context;

    UNREFERENCED_PARAMETER(target);
    UNREFERENCED_PARAMETER(flags);

    *width = d->width;
    *height = d->height;
    *format = D3DDDIFMT_X8R8G8B8;

    return STATUS_SUCCESS;
}

static VOID SystemDisplayWrite(PVOID context, PVOID source, UINT width, UINT height, UINT stride, UINT x, UINT y)
{
    PDEV d = (PDEV)context;
    UINT row;

    if (!d->fb || x + width > d->width || y + height > d->height)
    {
        return;
    }

    for (row = 0; row < height; row++)
    {
        RtlCopyMemory(d->fb + d->offset + (SIZE_T)(y + row) * d->pitch + (SIZE_T)x * 4,
            (const UCHAR*)source + (SIZE_T)row * stride, (SIZE_T)width * 4);
    }
}


NTSTATUS DriverEntry(PDRIVER_OBJECT driver, PUNICODE_STRING registry)
{
    KMDDOD_INITIALIZATION_DATA init;

    RtlZeroMemory(&init, sizeof(init));
    init.Version = DXGKDDI_INTERFACE_VERSION_WIN8;
    init.DxgkDdiAddDevice = AddDevice;
    init.DxgkDdiStartDevice = StartDevice;
    init.DxgkDdiStopDevice = StopDevice;
    init.DxgkDdiRemoveDevice = RemoveDevice;
    init.DxgkDdiDispatchIoRequest = DispatchIoRequest;
    init.DxgkDdiInterruptRoutine = InterruptRoutine;
    init.DxgkDdiDpcRoutine = DpcRoutine;
    init.DxgkDdiQueryChildRelations = QueryChildRelations;
    init.DxgkDdiQueryChildStatus = QueryChildStatus;
    init.DxgkDdiQueryDeviceDescriptor = QueryDeviceDescriptor;
    init.DxgkDdiSetPowerState = SetPowerState;
    init.DxgkDdiResetDevice = ResetDevice;
    init.DxgkDdiUnload = Unload;
    init.DxgkDdiQueryAdapterInfo = QueryAdapterInfo;
    init.DxgkDdiSetPointerPosition = SetPointerPosition;
    init.DxgkDdiSetPointerShape = SetPointerShape;
    init.DxgkDdiIsSupportedVidPn = IsSupportedVidPn;
    init.DxgkDdiRecommendFunctionalVidPn = RecommendFunctionalVidPn;
    init.DxgkDdiEnumVidPnCofuncModality = EnumVidPnCofuncModality;
    init.DxgkDdiSetVidPnSourceVisibility = SetVidPnSourceVisibility;
    init.DxgkDdiCommitVidPn = CommitVidPn;
    init.DxgkDdiUpdateActiveVidPnPresentPath = UpdateActiveVidPnPresentPath;
    init.DxgkDdiRecommendMonitorModes = RecommendMonitorModes;
    init.DxgkDdiQueryVidPnHWCapability = QueryVidPnHWCapability;
    init.DxgkDdiPresentDisplayOnly = PresentDisplayOnly;
    init.DxgkDdiStopDeviceAndReleasePostDisplayOwnership = StopDeviceAndReleasePostDisplayOwnership;
    init.DxgkDdiSystemDisplayEnable = SystemDisplayEnable;
    init.DxgkDdiSystemDisplayWrite = SystemDisplayWrite;

    return DxgkInitializeDisplayOnlyDriver(driver, registry, &init);
}
