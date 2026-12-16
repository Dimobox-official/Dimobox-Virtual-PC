/*
 * Dimobox GPU — мини-порт видео (XPDM) для Windows 2000, XP, 2003, Vista, 7 (x86 и x64).
 * Режимы, кадр в BAR0, кольцо команд в конце видеопамяти. Рисует драйвер экрана dimoboxd.dll.
 */
#include <dderror.h>
#include <devioctl.h>
#include <miniport.h>
#include <ntddvdeo.h>
#include <video.h>

#include "..\..\common\dimobox_gpu.h"

#define MAX_MODES 64

typedef struct _DEVICE
{
    PHYSICAL_ADDRESS frame;     /* физический адрес BAR0 */
    ULONG vramSize;
    ULONG ioPort;               /* номер порта BAR1 */
    PUCHAR io;                  /* он же для VideoPortWritePortUlong */
    ULONG maxWidth, maxHeight;
    ULONG modeCount;
    ULONG current;
    ULONG curWidth, curHeight, curBpp;  /* установленный режим: остаётся в списке при пересборке */
    ULONG hostWidth, hostHeight;        /* размер окна хоста, под который собран список */
    VIDEO_MODE_INFORMATION modes[MAX_MODES];
} DEVICE, *PDEVICE;


static void RegWrite(PDEVICE d, ULONG index, ULONG value)
{
    VideoPortWritePortUlong((PULONG)(d->io + DGPU_PORT_INDEX), index);
    VideoPortWritePortUlong((PULONG)(d->io + DGPU_PORT_VALUE), value);
}


static ULONG RegRead(PDEVICE d, ULONG index)
{
    VideoPortWritePortUlong((PULONG)(d->io + DGPU_PORT_INDEX), index);
    return VideoPortReadPortUlong((PULONG)(d->io + DGPU_PORT_VALUE));
}


static void AddMode(PDEVICE d, ULONG w, ULONG h, ULONG bpp)
{
    PVIDEO_MODE_INFORMATION m;
    ULONG i, stride = (w * (bpp / 8) + 3) & ~3UL;

    if (d->modeCount >= MAX_MODES || w == 0 || h == 0 || w > d->maxWidth || h > d->maxHeight ||
        stride * h > d->vramSize - DGPU_RING_SIZE)
    {
        return;
    }

    for (i = 0; i < d->modeCount; i++)
    {
        if (d->modes[i].VisScreenWidth == w && d->modes[i].VisScreenHeight == h && d->modes[i].BitsPerPlane == bpp)
        {
            return;
        }
    }

    m = &d->modes[d->modeCount];
    VideoPortZeroMemory(m, sizeof(*m));
    m->Length = sizeof(*m);
    m->ModeIndex = d->modeCount;
    m->VisScreenWidth = w;
    m->VisScreenHeight = h;
    m->ScreenStride = stride;
    m->NumberOfPlanes = 1;
    m->BitsPerPlane = bpp;
    m->Frequency = 60;
    m->XMillimeter = 320;
    m->YMillimeter = 240;
    m->AttributeFlags = VIDEO_MODE_COLOR | VIDEO_MODE_GRAPHICS;
    m->VideoMemoryBitmapWidth = w;
    m->VideoMemoryBitmapHeight = h;

    if (bpp == 16)
    {
        m->NumberRedBits = 5;
        m->NumberGreenBits = 6;
        m->NumberBlueBits = 5;
        m->RedMask = 0xF800;
        m->GreenMask = 0x07E0;
        m->BlueMask = 0x001F;
    }
    else
    {
        m->NumberRedBits = 8;
        m->NumberGreenBits = 8;
        m->NumberBlueBits = 8;
        m->RedMask = 0xFF0000;
        m->GreenMask = 0x00FF00;
        m->BlueMask = 0x0000FF;
    }

    d->modeCount++;
}


static void BuildModes(PDEVICE d)
{
    static const USHORT sizes[][2] =
    {
        { 640, 480 }, { 800, 600 }, { 1024, 768 }, { 1152, 864 }, { 1280, 720 }, { 1280, 768 }, { 1280, 800 },
        { 1280, 960 }, { 1280, 1024 }, { 1360, 768 }, { 1366, 768 }, { 1440, 900 }, { 1600, 900 }, { 1600, 1200 },
        { 1680, 1050 }, { 1920, 1080 }, { 1920, 1200 }, { 2048, 1152 }, { 2560, 1440 }, { 2560, 1600 }, { 3392, 2400 }, { 3840, 2160 }
    };
    ULONG hostW = RegRead(d, DGPU_REG_HOST_WIDTH), hostH = RegRead(d, DGPU_REG_HOST_HEIGHT);
    ULONG i, b;

    d->modeCount = 0;
    d->hostWidth = hostW;
    d->hostHeight = hostH;

    for (b = 0; b < 2; b++)
    {
        ULONG bpp = b == 0 ? 32 : 16;

        /* размер окна хоста (телефона) — первым */
        if (hostW >= 640 && hostH >= 400)
        {
            AddMode(d, hostW & ~7UL, hostH, bpp);
        }

        for (i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++)
        {
            AddMode(d, sizes[i][0], sizes[i][1], bpp);
        }
    }

    /* установленный режим не должен пропасть из списка (окно потянули после его выбора) */
    d->current = 0;

    if (d->curWidth)
    {
        AddMode(d, d->curWidth, d->curHeight, d->curBpp);

        for (i = 0; i < d->modeCount; i++)
        {
            if (d->modes[i].VisScreenWidth == d->curWidth && d->modes[i].VisScreenHeight == d->curHeight &&
                d->modes[i].BitsPerPlane == d->curBpp)
            {
                d->current = i;
            }
        }
    }
}


static VP_STATUS SetMode(PDEVICE d, ULONG index)
{
    PVIDEO_MODE_INFORMATION m;

    if (index >= d->modeCount)
    {
        return ERROR_INVALID_PARAMETER;
    }

    m = &d->modes[index];
    RegWrite(d, DGPU_REG_ENABLE, 0);
    RegWrite(d, DGPU_REG_WIDTH, m->VisScreenWidth);
    RegWrite(d, DGPU_REG_HEIGHT, m->VisScreenHeight);
    RegWrite(d, DGPU_REG_BPP, m->BitsPerPlane);
    RegWrite(d, DGPU_REG_PITCH, m->ScreenStride);
    RegWrite(d, DGPU_REG_FB_OFFSET, 0);

    /* кольцо: конец видеопамяти, голова и хвост — с нуля */
    RegWrite(d, DGPU_REG_RING_LO, d->frame.LowPart + d->vramSize - DGPU_RING_SIZE);
    RegWrite(d, DGPU_REG_RING_HI, (ULONG)d->frame.HighPart);
    RegWrite(d, DGPU_REG_RING_SIZE, DGPU_RING_SIZE);
    RegWrite(d, DGPU_REG_CURSOR_ON, 0);
    RegWrite(d, DGPU_REG_ENABLE, 1);
    d->current = index;
    d->curWidth = m->VisScreenWidth;
    d->curHeight = m->VisScreenHeight;
    d->curBpp = m->BitsPerPlane;

    return NO_ERROR;
}


static VP_STATUS HwFindAdapter(PVOID ext, PVOID context, PWSTR args, PVIDEO_PORT_CONFIG_INFO config, PUCHAR again)
{
    PDEVICE d = (PDEVICE)ext;
    VIDEO_ACCESS_RANGE ranges[4];
    ULONG i, haveFrame = 0, haveIo = 0;
    VP_STATUS status;
    static WCHAR chip[] = L"Dimobox GPU";
    static WCHAR dac[] = L"Dimobox";
    static WCHAR adapter[] = L"Dimobox GPU";

    UNREFERENCED_PARAMETER(context);
    UNREFERENCED_PARAMETER(args);
    *again = FALSE;

    if (config->Length < sizeof(VIDEO_PORT_CONFIG_INFO))
    {
        return ERROR_INVALID_PARAMETER;
    }

    VideoPortZeroMemory(ranges, sizeof(ranges));
    status = VideoPortGetAccessRanges(ext, 0, NULL, 4, ranges, NULL, NULL, NULL);

    if (status != NO_ERROR)
    {
        return status;
    }

    for (i = 0; i < 4; i++)
    {
        if (ranges[i].RangeLength == 0)
        {
            continue;
        }

        if (ranges[i].RangeInIoSpace && !haveIo)
        {
            d->ioPort = ranges[i].RangeStart.LowPart;
            haveIo = 1;
        }
        else if (!ranges[i].RangeInIoSpace && !haveFrame)
        {
            d->frame = ranges[i].RangeStart;
            d->vramSize = ranges[i].RangeLength;
            haveFrame = 1;
        }
    }

    if (!haveIo || !haveFrame)
    {
        return ERROR_DEV_NOT_EXIST;
    }

    {
        PHYSICAL_ADDRESS port;

        port.QuadPart = d->ioPort;
        d->io = (PUCHAR)VideoPortGetDeviceBase(ext, port, 16, VIDEO_MEMORY_SPACE_IO);
    }

    if (!d->io || RegRead(d, DGPU_REG_ID) != DGPU_MAGIC)
    {
        return ERROR_DEV_NOT_EXIST;
    }

    /* настоящий размер видеопамяти (BAR округлён до степени двойки) */
    i = RegRead(d, DGPU_REG_VRAM_SIZE);

    if (i && i < d->vramSize)
    {
        d->vramSize = i;
    }

    d->maxWidth = RegRead(d, DGPU_REG_MAX_WIDTH);
    d->maxHeight = RegRead(d, DGPU_REG_MAX_HEIGHT);
    BuildModes(d);

    if (d->modeCount == 0)
    {
        return ERROR_DEV_NOT_EXIST;
    }

    /* окно VGA (int 10h) не эмулируем */
    config->NumEmulatorAccessEntries = 0;
    config->EmulatorAccessEntries = NULL;
    config->EmulatorAccessEntriesContext = 0;
    config->VdmPhysicalVideoMemoryAddress.QuadPart = 0;
    config->VdmPhysicalVideoMemoryLength = 0;
    config->HardwareStateSize = 0;

    VideoPortSetRegistryParameters(ext, L"HardwareInformation.ChipType", chip, sizeof(chip));
    VideoPortSetRegistryParameters(ext, L"HardwareInformation.DacType", dac, sizeof(dac));
    VideoPortSetRegistryParameters(ext, L"HardwareInformation.MemorySize", &d->vramSize, sizeof(ULONG));
    VideoPortSetRegistryParameters(ext, L"HardwareInformation.AdapterString", adapter, sizeof(adapter));

    return NO_ERROR;
}


static BOOLEAN HwInitialize(PVOID ext)
{
    UNREFERENCED_PARAMETER(ext);
    return TRUE;
}


static BOOLEAN HwStartIO(PVOID ext, PVIDEO_REQUEST_PACKET rp)
{
    PDEVICE d = (PDEVICE)ext;
    VP_STATUS status = ERROR_INVALID_FUNCTION;
    ULONG need = 0;

    switch (rp->IoControlCode)
    {
    case IOCTL_VIDEO_QUERY_NUM_AVAIL_MODES:
    {
        PVIDEO_NUM_MODES n = (PVIDEO_NUM_MODES)rp->OutputBuffer;

        need = sizeof(VIDEO_NUM_MODES);

        if (rp->OutputBufferLength < need)
        {
            status = ERROR_INSUFFICIENT_BUFFER;
            break;
        }

        /* Windows перечитывает список режимов: окно хоста могли потянуть — список под новый размер */
        if (RegRead(d, DGPU_REG_HOST_WIDTH) != d->hostWidth || RegRead(d, DGPU_REG_HOST_HEIGHT) != d->hostHeight)
        {
            BuildModes(d);
        }

        n->NumModes = d->modeCount;
        n->ModeInformationLength = sizeof(VIDEO_MODE_INFORMATION);
        status = NO_ERROR;
        break;
    }

    case IOCTL_VIDEO_QUERY_AVAIL_MODES:
        need = d->modeCount * sizeof(VIDEO_MODE_INFORMATION);

        if (rp->OutputBufferLength < need)
        {
            status = ERROR_INSUFFICIENT_BUFFER;
            break;
        }

        VideoPortMoveMemory(rp->OutputBuffer, d->modes, need);
        status = NO_ERROR;
        break;

    case IOCTL_VIDEO_QUERY_CURRENT_MODE:
        need = sizeof(VIDEO_MODE_INFORMATION);

        if (rp->OutputBufferLength < need)
        {
            status = ERROR_INSUFFICIENT_BUFFER;
            break;
        }

        VideoPortMoveMemory(rp->OutputBuffer, &d->modes[d->current], need);
        status = NO_ERROR;
        break;

    case IOCTL_VIDEO_SET_CURRENT_MODE:
        if (rp->InputBufferLength < sizeof(VIDEO_MODE))
        {
            status = ERROR_INSUFFICIENT_BUFFER;
            break;
        }

        status = SetMode(d, ((PVIDEO_MODE)rp->InputBuffer)->RequestedMode & ~VIDEO_MODE_NO_ZERO_MEMORY);
        break;

    case IOCTL_VIDEO_MAP_VIDEO_MEMORY:
    {
        PVIDEO_MEMORY_INFORMATION info = (PVIDEO_MEMORY_INFORMATION)rp->OutputBuffer;
        ULONG inIo = VIDEO_MEMORY_SPACE_MEMORY, length = d->vramSize;
        PVOID address;

        need = sizeof(VIDEO_MEMORY_INFORMATION);

        if (rp->OutputBufferLength < need || rp->InputBufferLength < sizeof(VIDEO_MEMORY))
        {
            status = ERROR_INSUFFICIENT_BUFFER;
            break;
        }

        address = ((PVIDEO_MEMORY)rp->InputBuffer)->RequestedVirtualAddress;
        status = VideoPortMapMemory(ext, d->frame, &length, &inIo, &address);

        if (status == NO_ERROR)
        {
            info->VideoRamBase = address;
            info->VideoRamLength = d->vramSize;
            info->FrameBufferBase = address;
            info->FrameBufferLength = d->modes[d->current].ScreenStride * d->modes[d->current].VisScreenHeight;
        }
        break;
    }

    case IOCTL_VIDEO_UNMAP_VIDEO_MEMORY:
        if (rp->InputBufferLength < sizeof(VIDEO_MEMORY))
        {
            status = ERROR_INSUFFICIENT_BUFFER;
            break;
        }

        status = VideoPortUnmapMemory(ext, ((PVIDEO_MEMORY)rp->InputBuffer)->RequestedVirtualAddress, 0);
        break;

    case IOCTL_VIDEO_RESET_DEVICE:
        RegWrite(d, DGPU_REG_CURSOR_ON, 0);
        RegWrite(d, DGPU_REG_ENABLE, 0);
        status = NO_ERROR;
        break;

    case IOCTL_DIMOBOX_QUERY_INFO:
    {
        DIMOBOX_INFO* info = (DIMOBOX_INFO*)rp->OutputBuffer;

        need = sizeof(DIMOBOX_INFO);

        if (rp->OutputBufferLength < need)
        {
            status = ERROR_INSUFFICIENT_BUFFER;
            break;
        }

        info->ioPort = d->ioPort;
        info->vramSize = d->vramSize;
        info->ringOffset = d->vramSize - DGPU_RING_SIZE;
        info->ringSize = DGPU_RING_SIZE;
        info->caps = RegRead(d, DGPU_REG_CAPS);
        status = NO_ERROR;
        break;
    }

    default:
        break;
    }

    rp->StatusBlock->Status = status;
    rp->StatusBlock->Information = status == NO_ERROR ? need : 0;

    return TRUE;
}


/* перезагрузка, синий экран: вернуть VGA, чтобы BIOS показал текст */
static BOOLEAN HwResetHw(PVOID ext, ULONG columns, ULONG rows)
{
    PDEVICE d = (PDEVICE)ext;

    UNREFERENCED_PARAMETER(columns);
    UNREFERENCED_PARAMETER(rows);
    RegWrite(d, DGPU_REG_CURSOR_ON, 0);
    RegWrite(d, DGPU_REG_ENABLE, 0);

    return FALSE;
}


static VP_STATUS HwGetPowerState(PVOID ext, ULONG id, PVIDEO_POWER_MANAGEMENT power)
{
    UNREFERENCED_PARAMETER(ext);
    UNREFERENCED_PARAMETER(id);
    UNREFERENCED_PARAMETER(power);
    return NO_ERROR;
}


static VP_STATUS HwSetPowerState(PVOID ext, ULONG id, PVIDEO_POWER_MANAGEMENT power)
{
    UNREFERENCED_PARAMETER(ext);
    UNREFERENCED_PARAMETER(id);
    UNREFERENCED_PARAMETER(power);
    return NO_ERROR;
}


static ULONG HwGetChildDescriptor(PVOID ext, PVIDEO_CHILD_ENUM_INFO info, PVIDEO_CHILD_TYPE type, PUCHAR descriptor,
    PULONG uid, PULONG unused)
{
    UNREFERENCED_PARAMETER(ext);
    UNREFERENCED_PARAMETER(descriptor);
    UNREFERENCED_PARAMETER(unused);

    /* один монитор без EDID */
    if (info->ChildIndex == 1)
    {
        *type = Monitor;
        *uid = 0;
        return VIDEO_ENUM_MORE_DEVICES;
    }

    return ERROR_NO_MORE_DEVICES;
}


ULONG DriverEntry(PVOID context1, PVOID context2)
{
    VIDEO_HW_INITIALIZATION_DATA init;

    VideoPortZeroMemory(&init, sizeof(init));
    init.HwInitDataSize = sizeof(init);
    init.HwFindAdapter = HwFindAdapter;
    init.HwInitialize = HwInitialize;
    init.HwStartIO = HwStartIO;
    init.HwResetHw = HwResetHw;
    init.HwGetPowerState = HwGetPowerState;
    init.HwSetPowerState = HwSetPowerState;
    init.HwGetVideoChildDescriptor = HwGetChildDescriptor;
    init.HwDeviceExtensionSize = sizeof(DEVICE);
    init.AdapterInterfaceType = PCIBus;

    return VideoPortInitialize(context1, context2, &init, NULL);
}
