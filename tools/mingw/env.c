#include <errno.h>
#include <stdlib.h>
#include <string.h>

// MSVCRT не экспортирует _dupenv_s. Выделяем копию тем же CRT, который её освободит.
#ifndef _UCRT
static int copy_env(char **value, size_t *length, const char *name)
{
    if (!value || !name) return EINVAL;
    *value = NULL;
    if (length) *length = 0;
    const char *source = getenv(name);
    if (!source) return 0;
    *value = _strdup(source);
    if (!*value) return ENOMEM;
    if (length) *length = strlen(*value) + 1;
    return 0;
}

int (*__imp__dupenv_s)(char **, size_t *, const char *) = copy_env;
#endif
