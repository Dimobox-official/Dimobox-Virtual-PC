#pragma once
// заглушка AOSP cutils: системные свойства через NDK __system_property_get
#include <sys/system_properties.h>
#include <string.h>
#define PROPERTY_VALUE_MAX PROP_VALUE_MAX
static inline int property_get(const char* key, char* value, const char* def)
{
    int len = __system_property_get(key, value);
    if (len <= 0 && def) { strcpy(value, def); len = (int)strlen(def); }
    return len;
}
