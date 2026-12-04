#include "early.h"
#include "lib/kprintf_internal.h"
#include "lib/string.h"

void kprintf_vemit(const char *format, va_list args) {
    char buffer[512];
    int length = vsnprintf(buffer, sizeof(buffer), format, args);
    if (length <= 0)
        return;
    if ((size_t)length >= sizeof(buffer))
        length = sizeof(buffer) - 1;

    for (int i = 0; i < length; ++i)
        arm_console_putc(buffer[i]);
}