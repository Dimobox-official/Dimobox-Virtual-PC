#ifndef DIMO_APP_H
#define DIMO_APP_H
#include <stdint.h>

// ABI переносимого C-модуля Dimobox Core, версия 1.
// Сборка WASI reactor; память экспортируется компоновщиком под именем memory.
#ifdef __cplusplus
extern "C" {
#endif

void dimo_init(void);
void dimo_frame(uint32_t milliseconds);
void dimo_key(uint32_t ascii, uint32_t scan);
// Адрес непрерывного кадра XRGB8888 внутри памяти модуля.
uint32_t dimo_pixels(void);
// Необязательны: без них размер кадра 320x200. Максимум 1024x1024.
uint32_t dimo_width(void);
uint32_t dimo_height(void);

#ifdef __cplusplus
}
#endif
#endif
