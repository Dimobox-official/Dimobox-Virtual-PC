#pragma once
// заглушка внутреннего заголовка AOSP для сборки в NDK
#include <android/log.h>
#define LOG_PRI(prio, tag, ...) __android_log_print(prio, tag, __VA_ARGS__)
