/*
 * Dimobox GPU: регистры и команды (общие для драйверов гостя: XPDM, WDDM, Win9x).
 * Описание устройства — DimoboxCore/PcDimoboxGpu.h и docs/notes/dimobox-gpu-plan.md (менять вместе).
 */
#ifndef DIMOBOX_GPU_H
#define DIMOBOX_GPU_H

#define DGPU_VENDOR         0xD1B0
#define DGPU_DEVICE         0x0001
#define DGPU_MAGIC          0xD1B00001UL

/* порты BAR1 */
#define DGPU_PORT_INDEX     0
#define DGPU_PORT_VALUE     4
#define DGPU_PORT_DOORBELL  8
#define DGPU_PORT_IRQ       12

/* регистры */
#define DGPU_REG_ID         0
#define DGPU_REG_CAPS       1
#define DGPU_REG_VRAM_SIZE  2
#define DGPU_REG_MAX_WIDTH  3
#define DGPU_REG_MAX_HEIGHT 4
#define DGPU_REG_ENABLE     5
#define DGPU_REG_WIDTH      6
#define DGPU_REG_HEIGHT     7
#define DGPU_REG_BPP        8
#define DGPU_REG_PITCH      9
#define DGPU_REG_FB_OFFSET  10
#define DGPU_REG_RING_LO    11
#define DGPU_REG_RING_HI    12
#define DGPU_REG_RING_SIZE  13
#define DGPU_REG_RING_HEAD  14
#define DGPU_REG_RING_TAIL  15
#define DGPU_REG_FENCE      16
#define DGPU_REG_IRQ_MASK   17
#define DGPU_REG_CURSOR_X   18
#define DGPU_REG_CURSOR_Y   19
#define DGPU_REG_CURSOR_ON  20
#define DGPU_REG_HOST_WIDTH 21
#define DGPU_REG_HOST_HEIGHT 22
#define DGPU_REG_ERROR      23
#define DGPU_REG_COMMANDS   24
#define DGPU_REG_DEBUG      25  /* только запись: метка отладки (видна в state.txt) */

/* команды кольца: слово 0 = код | (длина в словах << 16) */
#define DGPU_CMD(op, words) ((unsigned long)(op) | ((unsigned long)(words) << 16))
#define DGPU_CMD_NOP            0
#define DGPU_CMD_FILL           1   /* x, y, w, h, цвет */
#define DGPU_CMD_COPY           2   /* sx, sy, dx, dy, w, h */
#define DGPU_CMD_UPDATE         3   /* x, y, w, h */
#define DGPU_CMD_FENCE          4   /* значение */
#define DGPU_CMD_CURSOR_DEFINE  5   /* w, h, hotX, hotY, w*h ARGB */
#define DGPU_CMD_CURSOR_MOVE    6   /* x, y, видим */
#define DGPU_CMD_SET_MODE       7   /* w, h, bpp, смещение */
#define DGPU_CMD_BLIT_GUEST     8   /* адрес lo, hi, шаг, dx, dy, w, h */
#define DGPU_CMD_3D             0x100   /* номер команды SVGA3D (1040..1999), затем её тело (svga3d_cmd.h, VGPU9) */

/* возможности (DGPU_REG_CAPS) */
#define DGPU_CAP_2D         0x001
#define DGPU_CAP_CURSOR     0x002
#define DGPU_CAP_IRQ        0x004
#define DGPU_CAP_FENCE      0x008
#define DGPU_CAP_3D         0x100

/* «GMR» в командах 3D (SVGAGuestPtr): видеопамять или сплошная физическая память гостя */
#define DGPU_GMR_VRAM       0xFFFFFFFEUL            /* смещение от начала BAR0 */
#define DGPU_GMR_PHYS(hi)   (0xD1B00000UL | ((hi) & 0xFFFF))   /* адрес = (hi << 32) + смещение */

/* кольцо драйверов Windows — в конце видеопамяти (64 КБ); кадр не заходит на него */
/* биты IRQ (порт +12, запись 1 — сброс; маска — DGPU_REG_IRQ_MASK) */
#define DGPU_IRQ_FENCE      1
#define DGPU_IRQ_ERROR      2
#define DGPU_IRQ_HOST_SIZE  4   /* окно хоста сменило размер */

#define DGPU_RING_SIZE      0x10000UL

/* свой запрос мини-порту (драйвер экрана XPDM): порт, смещение кольца в видеопамяти */
#define IOCTL_DIMOBOX_QUERY_INFO CTL_CODE(FILE_DEVICE_VIDEO, 0x9D0, METHOD_BUFFERED, FILE_ANY_ACCESS)

typedef struct _DIMOBOX_INFO
{
    unsigned long ioPort;       /* база портов BAR1 */
    unsigned long vramSize;
    unsigned long ringOffset;   /* смещение кольца от начала видеопамяти */
    unsigned long ringSize;
    unsigned long caps;
} DIMOBOX_INFO;

/*
 * 3D из программы гостя (XP/7, драйвер экрана XPDM): ExtEscape на DC экрана.
 *   DGPU_ESC_QUERY  — вход нет, выход DGPU_ESC_INFO.
 *   DGPU_ESC_WRITE  — вход: смещение в рабочей области (слово), затем байты; копируются в видеопамять.
 *   DGPU_ESC_SUBMIT — вход: команды кольца целиком (заголовок | длина << 16 ...), разрешены NOP, UPDATE, FENCE и
 *                     CMD_3D; ссылки на память гостя (SURFACE_DMA, END/WAIT_QUERY) — только DGPU_GMR_VRAM внутри
 *                     рабочей области. Выход (необязательно): слово — 0 успех, иначе номер плохого слова + 1.
 *                     Карта выполняет команды сразу: после возврата всё нарисовано.
 *   DGPU_ESC_READ   — вход: смещение в рабочей области, число байт (два слова); выход: байты (чтение кадра после
 *                     SURFACE_DMA в память гостя — GetRenderTargetData, LockRect цели рисования).
 * Рабочая область — видеопамять между кадром и кольцом (смещение от начала BAR0, для SURFACE_DMA).
 */
#define DGPU_ESC_QUERY      0x0D1B0001
#define DGPU_ESC_WRITE      0x0D1B0002
#define DGPU_ESC_SUBMIT     0x0D1B0003
#define DGPU_ESC_READ       0x0D1B0004

typedef struct _DGPU_ESC_INFO
{
    unsigned long magic;            /* DGPU_MAGIC */
    unsigned long caps;
    unsigned long vramSize;
    unsigned long width, height, bpp, stride;
    unsigned long scratchOffset;    /* от начала видеопамяти; 0 — нет */
    unsigned long scratchSize;
} DGPU_ESC_INFO;

#endif
