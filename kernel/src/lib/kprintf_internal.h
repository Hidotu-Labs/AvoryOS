#ifndef LIB_KPRINTF_INTERNAL_H
#define LIB_KPRINTF_INTERNAL_H

#include <stdarg.h>

void kprintf_vemit(const char *fmt, va_list ap);

#endif