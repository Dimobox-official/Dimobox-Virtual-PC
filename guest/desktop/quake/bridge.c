// Программный Quake 1 в отдельном переносимом модуле.
#include <stdint.h>
#include <string.h>
#include "quakegeneric.h"

static uint32_t pixels[320*240], palette[256];
static uint16_t keys[512];
static unsigned head, tail;
static uint32_t clock_ms, release_at[256];

void QG_Init(void) {}
void QG_Quit(void) {}
void QG_SetPalette(unsigned char rgb[768])
{
    for (int i=0;i<256;i++) palette[i]=((uint32_t)rgb[i*3]<<16)|((uint32_t)rgb[i*3+1]<<8)|rgb[i*3+2];
}
void QG_DrawFrame(void* buffer)
{
    unsigned char* data=buffer;
    for (int i=0;i<320*240;i++) pixels[i]=palette[data[i]];
}
void QG_GetMouseMove(int* x,int* y) { *x=0;*y=0; }
void QG_GetJoyAxes(float* axes) { for(int i=0;i<QUAKEGENERIC_JOY_MAX_AXES;i++) axes[i]=0; }
int QG_GetKey(int* down,int* key)
{
    if (head==tail) return 0;
    uint16_t value=keys[(tail++)&511];*down=(value&256)!=0;*key=value&255;
    return 1;
}
static void push(int key,int down)
{
    if(head-tail<512) keys[(head++)&511]=(uint16_t)key|(down?256:0);
}
__attribute__((visibility("default"))) void dimo_init(void)
{
    static char* argv[]={"quake","-nosound","+map","e1m1"};
    QG_Create(sizeof(argv)/sizeof(argv[0]),argv);
}
__attribute__((visibility("default"))) void dimo_frame(uint32_t milliseconds)
{
    clock_ms=milliseconds;
    for(int i=0;i<256;i++) if(release_at[i] && (int32_t)(clock_ms-release_at[i])>=0) {push(i,0);release_at[i]=0;}
    QG_Tick(1.0/30.0);
}
__attribute__((visibility("default"))) void dimo_key(uint32_t ascii,uint32_t scan)
{
    int key=(int)ascii;
    if(scan==72 || ascii=='w' || ascii=='W') key=K_UPARROW;
    if(scan==80 || ascii=='s' || ascii=='S') key=K_DOWNARROW;
    if(scan==75 || ascii=='a' || ascii=='A') key=K_LEFTARROW;
    if(scan==77 || ascii=='d' || ascii=='D') key=K_RIGHTARROW;
    if(ascii=='f' || ascii=='F') key=K_CTRL;
    if(!key || key>255)return;
    if(!release_at[key])push(key,1);
    release_at[key]=clock_ms+180;
}
__attribute__((visibility("default"))) uint32_t dimo_pixels(void) {return (uint32_t)(uintptr_t)pixels;}
__attribute__((visibility("default"))) uint32_t dimo_width(void) {return 320;}
__attribute__((visibility("default"))) uint32_t dimo_height(void) {return 240;}
