// Порт doomgeneric для переносимого модуля Dimobox Core (WASI reactor).
#include <stdint.h>
#include "doomgeneric.h"
#include "doomkeys.h"

static uint32_t clock_ms = 1, origin, previous;
static uint16_t queue[512];
static uint32_t head, tail;
static uint32_t release_at[256];

static void push(unsigned char key, int pressed)
{
    if (head - tail < 512) queue[(head++) & 511] = (uint16_t)key | (pressed ? 256 : 0);
}

void DG_Init(void) {}
void DG_DrawFrame(void) {}
void DG_SetWindowTitle(const char* title) { (void)title; }
void DG_SleepMs(uint32_t ms) { clock_ms += ms ? ms : 1; }
uint32_t DG_GetTicksMs(void) { return clock_ms; }
int DG_GetKey(int* pressed, unsigned char* key)
{
    if (head == tail) return 0;
    uint16_t value = queue[(tail++) & 511];
    *pressed = (value & 256) != 0;
    *key = (unsigned char)value;
    return 1;
}

__attribute__((visibility("default"))) void dimo_init(void)
{
    static char* argv[] = { "doom", "-iwad", "doom.wad", "-config", "doom.cfg", "-nosound", "-nomusic", "-warp", "1", "1", "-skill", "2" };
    doomgeneric_Create(sizeof(argv) / sizeof(argv[0]), argv);
}

__attribute__((visibility("default"))) void dimo_frame(uint32_t milliseconds)
{
    if (!origin) { origin = milliseconds; previous = milliseconds; }
    uint32_t delta = milliseconds - previous;
    previous = milliseconds;
    clock_ms += delta > 200 ? 200 : delta;
    for (int i = 0; i < 256; i++)
    {
        if (release_at[i] && clock_ms >= release_at[i]) { push((unsigned char)i, 0); release_at[i] = 0; }
    }
    doomgeneric_Tick();
}

__attribute__((visibility("default"))) void dimo_key(uint32_t ascii, uint32_t scan)
{
    unsigned char key = (unsigned char)ascii;
    if (scan == 72 || ascii == 'w' || ascii == 'W') key = KEY_UPARROW;
    if (scan == 80 || ascii == 's' || ascii == 'S') key = KEY_DOWNARROW;
    if (scan == 75 || ascii == 'a' || ascii == 'A') key = KEY_LEFTARROW;
    if (scan == 77 || ascii == 'd' || ascii == 'D') key = KEY_RIGHTARROW;
    if (ascii == 'f' || ascii == 'F') key = KEY_FIRE;
    if (ascii == ' ') key = KEY_USE;
    if (!key) return;
    if (!release_at[key]) push(key, 1);
    release_at[key] = clock_ms + 180;
}

__attribute__((visibility("default"))) uint32_t dimo_pixels(void)
{
    return (uint32_t)(uintptr_t)DG_ScreenBuffer;
}

// Внутри WASM нет командной оболочки хоста.
int system(const char* command) { (void)command; return -1; }
